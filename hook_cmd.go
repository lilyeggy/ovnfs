package main

import (
	"cmp"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"os/exec"
	"os/signal"
	"path/filepath"
	"runtime"
	"slices"
	"strconv"
	"strings"
	"syscall"

	"github.com/alecthomas/kong"
	"github.com/stencil-hq/ovnfs/admin"
	"github.com/stencil-hq/ovnfs/api"
	"github.com/stencil-hq/ovnfs/internal/hooklib"
	"github.com/stencil-hq/ovnfs/manifest"
)

func selectRunHook(explicit *bool, proto string) (bool, error) {
	if explicit != nil {
		return *explicit, nil
	}
	val := os.Getenv("OVNFS_HOOK")
	if val == "" {
		home, err := os.UserHomeDir()
		if err != nil {
			return false, err
		}
		conf, err := manifest.UserDaemon(home)
		if err != nil {
			return false, err
		}
		val = conf.Hook
	}
	if val == "" {
		return proto == "hook", nil
	}
	enabled, err := strconv.ParseBool(val)
	if err != nil {
		return false, fmt.Errorf("invalid hook setting %q: %w", val, err)
	}
	return enabled, nil
}

func resolveHook(w admin.Welcome, override string) (string, error) {
	if !hookSupported() {
		return "", errors.New("hook is supported on macOS and Linux only")
	}
	if w.HookSocket == "" {
		return "", errors.New("daemon does not serve a hook socket; set hook_server true and restart, or start with serve --hook-server")
	}
	lib, err := hooklib.Resolve(w.State, override)
	if err == nil && (strings.ContainsRune(lib, ':') || runtime.GOOS == "linux" && strings.ContainsAny(lib, " \t\n")) {
		return "", fmt.Errorf("hook: the dynamic loader cannot represent library path %q", lib)
	}
	return lib, err
}

// virtualDir canonicalizes the known mount aliases without traversing the export itself.
func virtualDir(mount, p string) (string, bool) {
	if !filepath.IsAbs(p) {
		return "", false
	}
	for _, prefix := range mountSpellings(mount) {
		if rel, err := filepath.Rel(prefix, p); err == nil && (rel == "." || filepath.IsLocal(rel)) {
			return filepath.Join(mount, rel), true
		}
	}
	return "", false
}

func hookWorkingDirectory(mount string) (string, error) {
	if dir, ok := virtualDir(mount, os.Getenv("PWD")); ok {
		return dir, nil
	}
	dir, err := os.Getwd()
	if err != nil && filepath.IsAbs(os.Getenv("PWD")) {
		return filepath.Clean(os.Getenv("PWD")), nil
	}
	return dir, err
}

type hookFlags struct {
	Checkout string `short:"c" help:"Start in this checkout (default: current directory)." completion-predictor:"checkout"`
	Dir      string `short:"C" help:"Working directory, relative to the checkout if named."`
	Lib      string `help:"Path to the hook library (overrides OVNFS_HOOK_LIB)."`
}

type hookCmd struct {
	hookFlags
	Args []string `arg:"" optional:"" passthrough:"" name:"-- CMD ..." help:"Command and arguments after --."`
}

// AfterApply preserves every argument following the command separator.
func (cmd *hookCmd) AfterApply(ctx *kong.Context) error {
	args := ctx.Args[1:]
	i := slices.Index(args, "--")
	if i < 0 || i+1 == len(args) {
		return errors.New("hook requires -- followed by a command")
	}
	var flags hookFlags
	p, err := kong.New(&flags, kong.Name("ovnfs hook"))
	if err != nil {
		return err
	}
	if _, err = p.Parse(args[:i]); err != nil {
		return err
	}
	cmd.hookFlags, cmd.Args = flags, args[i+1:]
	return nil
}

// Run starts the child in the export without touching a kernel checkout.
func (cmd *hookCmd) Run(c *cli) error {
	c.json = false
	cl, err := c.client()
	if err != nil {
		return err
	}
	w := cl.Welcome()
	lib, err := resolveHook(w, cmd.Lib)
	if err != nil {
		return err
	}
	var dir string
	if cmd.Checkout != "" {
		ls, err := call[api.LsReply](c, "ls", api.LsArgs{})
		if err != nil {
			return err
		}
		i := slices.IndexFunc(ls.Checkouts, func(co api.Checkout) bool { return co.Name == cmd.Checkout })
		if i < 0 {
			return fmt.Errorf("hook: no checkout %s", cmd.Checkout)
		}
		dir = ls.Checkouts[i].Path
	} else {
		dir, err = hookWorkingDirectory(w.Mount)
		if err != nil {
			return err
		}
	}
	if filepath.IsAbs(cmd.Dir) {
		dir = filepath.Clean(cmd.Dir)
	} else {
		dir = filepath.Join(dir, cmd.Dir)
	}
	name := cmd.Checkout
	if name == "" {
		if virtual, ok := virtualDir(w.Mount, dir); ok {
			rel, _ := filepath.Rel(w.Mount, virtual)
			if rel != "." {
				name, _, _ = strings.Cut(rel, string(filepath.Separator))
			}
		}
	}
	child, err := prepareHookedCommand(hookLaunchSpec{Welcome: w, Lib: lib, Dir: dir, Args: cmd.Args, Checkout: name})
	if err != nil {
		return err
	}
	signals := make(chan os.Signal, 2)
	signal.Notify(signals, os.Interrupt, syscall.SIGTERM)
	defer signal.Stop(signals)
	return runChild(child, signals)
}

type hookEnvCmd struct {
	Shell string `default:"auto" enum:"auto,sh,bash,zsh,fish" help:"Shell syntax (auto detects $SHELL)."`
	Unset bool   `help:"Remove this hook's environment settings; no daemon is needed."`
	Lib   string `help:"Path to the hook library (overrides OVNFS_HOOK_LIB)."`
}

func hookLoader() string {
	if runtime.GOOS == "darwin" {
		return "DYLD_INSERT_LIBRARIES"
	}
	return "LD_PRELOAD"
}

var publicHookKeys = []string{"OVNFS_HOOK_LIB", "OVNFS_HOOK_SOCK", "OVNFS_HOOK_MOUNT", "OVNFS_HOOK_EMPTY_DIR"}
var internalHookKeys = []string{"OVNFS_HOOK_ROOT", "OVNFS_HOOK_CWD", "OVNFS_HOOK_INHERIT", "OVNFS_HOOK_FDS"}

func hookVars(w admin.Welcome, lib string) map[string]string {
	return map[string]string{"OVNFS_HOOK_LIB": lib, "OVNFS_HOOK_SOCK": w.HookSocket, "OVNFS_HOOK_MOUNT": filepath.Clean(w.Mount), "OVNFS_HOOK_EMPTY_DIR": hookEmptyDir(w.State)}
}

// Run prints settings for future children of the shell, or removes this hook alone.
func (cmd *hookEnvCmd) Run(c *cli) error {
	shell := cmd.Shell
	if shell == "auto" {
		shell = filepath.Base(os.Getenv("SHELL"))
	}
	if cmd.Unset {
		c.autostart = false
		return printHookEnv(stdout, shell, nil)
	}
	cl, err := c.client()
	if err != nil {
		return err
	}
	w := cl.Welcome()
	lib, err := resolveHook(w, cmd.Lib)
	if err != nil {
		return err
	}
	vars := hookVars(w, lib)
	if c.json {
		loader := hookLoader()
		vars[loader] = withLoader(os.Getenv(loader), lib)
		return json.NewEncoder(stdout).Encode(map[string]any{"lib": lib, "socket": w.HookSocket, "mount": w.Mount, "loader_env": loader, "env": vars})
	}
	if runtime.GOOS == "darwin" && isTerminal(os.Stderr) {
		fmt.Fprintln(stderr, "note: hook-env affects eligible child programs only; use the mount for protected macOS tools")
	}
	return printHookEnv(stdout, shell, vars)
}

// printHookEnv edits the loader list in the receiving shell (not this process),
// preserving other preloads even when the OS sanitized the CLI's environment.
func printHookEnv(w io.Writer, shell string, vars map[string]string) error {
	var b strings.Builder
	loader := hookLoader()
	keys := strings.Join(publicHookKeys, " ") + " " + strings.Join(internalHookKeys, " ")
	if shell == "fish" {
		if vars == nil {
			fmt.Fprintf(&b, `if set -q OVNFS_HOOK_LIB; and set -q %[1]s
  set -l kept
  for entry in (string split : -- "$%[1]s")
    if test "$entry" != "$OVNFS_HOOK_LIB"; and test -n "$entry"
      set -a kept "$entry"
    end
  end
  if test (count $kept) -gt 0
    set -gx %[1]s (string join : -- $kept)
  else
    set -e %[1]s
  end
end
`, loader)
			for k := range strings.FieldsSeq(keys) {
				fmt.Fprintf(&b, "set -e %s\n", k)
			}
		} else {
			for _, k := range publicHookKeys {
				quoted := strings.NewReplacer(`\`, `\\`, `'`, `\'`).Replace(vars[k])
				fmt.Fprintf(&b, "set -gx %s '%s'\n", k, quoted)
			}
			fmt.Fprintf(&b, `if not contains -- "$OVNFS_HOOK_LIB" (string split : -- "$%[1]s")
  if set -q %[1]s; and test -n "$%[1]s"
    set -gx %[1]s "$OVNFS_HOOK_LIB:$%[1]s"
  else
    set -gx %[1]s "$OVNFS_HOOK_LIB"
  end
end
`, loader)
		}
	} else if vars == nil {
		fmt.Fprintf(&b, `if [ -n "${OVNFS_HOOK_LIB:-}" ] && [ -n "${%[1]s:-}" ]; then
  %[1]s=$(rest=$%[1]s:; sep=; while [ -n "$rest" ]; do entry=${rest%%%%:*}; rest=${rest#*:}; if [ -n "$entry" ] && [ "$entry" != "$OVNFS_HOOK_LIB" ]; then printf '%%s%%s' "$sep" "$entry"; sep=:; fi; done)
  if [ -n "$%[1]s" ]; then export %[1]s; else unset %[1]s; fi
fi
unset %[2]s
`, loader, keys)
	} else {
		for _, k := range publicHookKeys {
			fmt.Fprintf(&b, "export %s=%s\n", k, shellQuote(vars[k]))
		}
		fmt.Fprintf(&b, `case ":${%[1]s:-}:" in
  *":$OVNFS_HOOK_LIB:"*) ;;
  *) export %[1]s="$OVNFS_HOOK_LIB${%[1]s:+:$%[1]s}" ;;
esac
`, loader)
	}
	_, err := io.WriteString(w, b.String())
	return err
}

// withoutHook removes active hook routing and this library's loader entry,
// preserving daemon configuration, library discovery and unrelated preloads.
func withoutHook(env []string) []string {
	lib := os.Getenv("OVNFS_HOOK_LIB")
	if lib == "" && os.Getenv("OVNFS_HOOK_SOCK") == "" {
		return env
	}
	out := env[:0]
	for _, e := range env {
		key, v, _ := strings.Cut(e, "=")
		if key == hookLoader() && lib != "" {
			parts := strings.FieldsFunc(v, loaderDelimiter)
			start := len(parts)
			parts = slices.DeleteFunc(parts, func(p string) bool { return p == lib })
			if len(parts) != start {
				if len(parts) == 0 {
					continue
				}
				e = key + "=" + strings.Join(parts, ":")
			}
		}
		if key != "OVNFS_HOOK_LIB" && (slices.Contains(publicHookKeys, key) || slices.Contains(internalHookKeys, key)) {
			continue
		}
		out = append(out, e)
	}
	return out
}

func unhookedEnv() []string { return withoutHook(os.Environ()) }

func loaderDelimiter(r rune) bool {
	return r == ':' || runtime.GOOS == "linux" && (r == ' ' || r == '\t' || r == '\n')
}

func withLoader(old, lib string) string {
	if old == "" || old == lib {
		return lib
	}
	previous := os.Getenv("OVNFS_HOOK_LIB")
	var list strings.Builder
	list.Grow(len(lib) + 1 + len(old))
	list.WriteString(lib)
	for _, p := range strings.FieldsFunc(old, loaderDelimiter) {
		if p != lib && p != previous {
			list.WriteByte(':')
			list.WriteString(p)
		}
	}
	return list.String()
}

type hookLaunchSpec struct {
	admin.Welcome
	Lib, Dir, Checkout string
	Args               []string
	Context            context.Context
}

// prepareHookedCommand sets a real host cwd and a separate canonical virtual cwd.
func prepareHookedCommand(s hookLaunchSpec) (*exec.Cmd, error) {
	if !hookSupported() {
		return nil, errors.New("hook is supported on macOS and Linux only")
	}
	vars := hookVars(s.Welcome, s.Lib)
	loader := hookLoader()
	vars[loader] = withLoader(os.Getenv(loader), s.Lib)
	dir, virtual, err := resolveHookPath(s.Mount, s.Dir)
	if err != nil {
		return nil, fmt.Errorf("hook: working directory: %w", err)
	}
	logical := dir
	if virtual {
		vars["OVNFS_HOOK_CWD"], dir = logical, hookEmptyDir(s.State)
	}
	vars["PWD"] = logical
	if s.Checkout != "" {
		vars["OVNFS_CHECKOUT"] = s.Checkout
	}
	target, virtual, err := hookExecutable(s.Mount, logical, s.Args[0])
	if err != nil {
		return nil, err
	}
	args := s.Args
	for depth := 0; ; depth++ {
		if virtual {
			if strings.ContainsRune(args[0], filepath.Separator) {
				args = slices.Clone(args)
				args[0] = target
			}
			target, err = hookTrampoline(s.Mount)
			if err != nil {
				return nil, err
			}
			args = append([]string{target, "--"}, args...)
			break
		}
		line, err := hookShebang(target)
		if err != nil {
			return nil, err
		}
		if line == "" {
			break
		}
		if depth == 4 {
			return nil, fmt.Errorf("hook: too many script interpreters for %s", s.Args[0])
		}
		interpreter, option := line, ""
		if i := strings.IndexAny(line, " \t"); i >= 0 {
			interpreter, option = line[:i], strings.TrimSpace(line[i:])
		}
		if !filepath.IsAbs(interpreter) {
			return nil, fmt.Errorf("hook: script interpreter %q must be an absolute path", interpreter)
		}
		prefix := []string{interpreter}
		if option != "" {
			prefix = append(prefix, option)
		}
		args = append(append(prefix, target), args[1:]...)
		target, virtual, err = hookExecutable(s.Mount, logical, interpreter)
		if err != nil {
			return nil, err
		}
	}
	target, err = eligibleHookExecutable(target)
	if err != nil {
		return nil, err
	}
	if err := checkHookLibrary(s.Lib, target); err != nil {
		return nil, err
	}
	cmd := exec.CommandContext(cmp.Or(s.Context, context.Background()), target, args[1:]...)
	cmd.Args[0] = args[0]
	cmd.Dir = dir
	for _, entry := range os.Environ() {
		key, _, _ := strings.Cut(entry, "=")
		if _, ok := vars[key]; !ok && key != "OVNFS_CHECKOUT" && !slices.Contains(internalHookKeys, key) {
			cmd.Env = append(cmd.Env, entry)
		}
	}
	for key, v := range vars {
		cmd.Env = append(cmd.Env, key+"="+v)
	}
	return cmd, nil
}

// hookShebang reads only the prefix the kernel would use to select a script
// interpreter. Launching the actual interpreter lets us check its eligibility.
func hookShebang(path string) (string, error) {
	f, err := os.Open(path)
	if err != nil {
		return "", err
	}
	defer f.Close()
	var buf [512]byte
	n, err := f.Read(buf[:])
	if err != nil && !errors.Is(err, io.EOF) {
		return "", err
	}
	if n < 2 || buf[0] != '#' || buf[1] != '!' {
		return "", nil
	}
	line, _, ok := strings.Cut(string(buf[2:n]), "\n")
	if !ok && n == len(buf) {
		return "", fmt.Errorf("hook: script interpreter line too long: %s", path)
	}
	line = strings.TrimSpace(line)
	if line == "" {
		return "", fmt.Errorf("hook: empty interpreter in %s", path)
	}
	return line, nil
}

// hookExecutable walks PATH relative to the child's logical cwd. Never stat a
// candidate in the virtual tree: the interposer resolves it in the trampoline.
func hookExecutable(mount, dir, program string) (string, bool, error) {
	if program == "" {
		return "", false, errors.New("hook: empty command")
	}
	dirs := filepath.SplitList(os.Getenv("PATH"))
	explicit := strings.ContainsRune(program, filepath.Separator)
	if explicit {
		dirs = []string{""}
	}
	for _, d := range dirs {
		p := program
		if !filepath.IsAbs(p) {
			if !filepath.IsAbs(d) {
				d = filepath.Join(dir, d)
			}
			p = filepath.Join(d, p)
		}
		real, virt, err := resolveHookPath(mount, p)
		if virt {
			return real, true, nil
		}
		if err == nil {
			var fi os.FileInfo
			fi, err = os.Stat(real)
			if err == nil && fi.Mode().IsRegular() && fi.Mode().Perm()&0111 != 0 {
				return real, false, nil
			}
		}
		if explicit && err != nil {
			return "", false, err
		}
	}
	return "", false, fmt.Errorf("hook: executable %q not found or not executable", program)
}

// resolveHookPath follows host symlinks a component at a time, stopping before
// the first virtual directory. EvalSymlinks would enter a dual-mode NFS mount.
func resolveHookPath(mount, p string) (string, bool, error) {
	p = filepath.Clean(p)
	if !filepath.IsAbs(p) {
		return "", false, fmt.Errorf("hook: expected an absolute path, got %q", p)
	}
	mounts := mountSpellings(mount)
	for links := 0; links <= 40; links++ {
		for _, m := range mounts {
			if rel, err := filepath.Rel(m, p); err == nil && (rel == "." || filepath.IsLocal(rel)) {
				return filepath.Join(mount, rel), true, nil
			}
		}
		prefix := filepath.VolumeName(p) + string(filepath.Separator)
		rest := strings.TrimPrefix(p, prefix)
		redirect := false
		for rest != "" {
			part, tail, _ := strings.Cut(rest, string(filepath.Separator))
			prefix = filepath.Join(prefix, part)
			fi, err := os.Lstat(prefix)
			if err != nil {
				return "", false, err
			}
			if fi.Mode()&os.ModeSymlink != 0 {
				dest, err := os.Readlink(prefix)
				if err != nil {
					return "", false, err
				}
				if !filepath.IsAbs(dest) {
					dest = filepath.Join(filepath.Dir(prefix), dest)
				}
				p = filepath.Join(dest, tail)
				redirect = true
				break
			}
			rest = tail
		}
		if !redirect {
			return p, false, nil
		}
	}
	return "", false, fmt.Errorf("hook: symlink loop resolving %s", p)
}

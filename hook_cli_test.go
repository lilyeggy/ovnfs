package main

import (
	"bytes"
	"context"
	"encoding/json"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"slices"
	"strings"
	"testing"

	"github.com/alecthomas/kong"
	"github.com/charmbracelet/colorprofile"
	"github.com/stencil-hq/ovnfs/admin"
	"github.com/stencil-hq/ovnfs/api"
	"github.com/stencil-hq/ovnfs/manifest"
)

func TestHookSettingsPrecedence(t *testing.T) {
	home := t.TempDir()
	t.Setenv("HOME", home)
	t.Setenv("USERPROFILE", home)
	t.Setenv("OVNFS_HOOK", "")
	explicit := false
	enabled, err := selectRunHook(nil, "hook")
	if !enabled || err != nil {
		t.Fatalf("mountless default = %t,%v", enabled, err)
	}
	doc := manifest.UserDoc(home)
	if err := os.MkdirAll(filepath.Dir(doc.Path), 0700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(doc.Path, []byte("hook: false\nhook_server: false\n"), 0600); err != nil {
		t.Fatal(err)
	}
	if got, err := selectRunHook(nil, "hook"); got || err != nil {
		t.Fatalf("user config = %t,%v", got, err)
	}
	t.Setenv("OVNFS_HOOK", "1")
	if got, err := selectRunHook(nil, "nfs"); !got || err != nil {
		t.Fatalf("env = %t,%v", got, err)
	}
	if got, err := selectRunHook(&explicit, "hook"); got || err != nil {
		t.Fatalf("flag = %t,%v", got, err)
	}
	t.Setenv("OVNFS_HOOK", "unknown")
	if _, err := selectRunHook(nil, "hook"); err == nil {
		t.Fatal("accepted invalid hook setting")
	}
	for _, key := range []string{"hook", "hook_server"} {
		path := filepath.Join(t.TempDir(), manifest.File)
		if err := os.MkdirAll(filepath.Dir(path), 0700); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(path, []byte(key+": true\n"), 0600); err != nil {
			t.Fatal(err)
		}
		if _, err := manifest.Load(filepath.Dir(filepath.Dir(path)), home, nil); err == nil {
			t.Fatalf("folder accepted user-only setting %q", key)
		}
	}
}

func TestHookGrammar(t *testing.T) {
	var root struct {
		Hook  hookCmd  `cmd:""`
		Serve serveCmd `cmd:""`
	}
	t.Setenv("OVNFS_HOOK_SERVER", "true")
	t.Setenv("OVNFS_HOOK_ARENA_SIZE", "8M")
	p, err := kong.New(&root, serveDefaults(manifest.Daemon{HookServer: "false"}))
	if err != nil {
		t.Fatal(err)
	}
	child := []string{"env", "--json", "--checkout", "--", ""}
	if _, err := p.Parse(append([]string{"hook", "--checkout", "lane", "--"}, child...)); err != nil {
		t.Fatal(err)
	}
	if root.Hook.Checkout != "lane" || !slices.Equal(root.Hook.Args, child) {
		t.Fatalf("child arguments lost: %+v", root.Hook)
	}
	if _, err := p.Parse([]string{"serve", "--proto", "hook", "--no-hook-server"}); err != nil {
		t.Fatal(err)
	}
	if root.Serve.Proto != "hook" || root.Serve.HookServer || root.Serve.HookArenaSize != 8<<20 {
		t.Fatalf("unexpected serve settings: %+v", root.Serve)
	}
	if _, err := p.Parse([]string{"serve", "--no-hook-server", "--hook-arena-size", "0"}); err == nil {
		t.Fatal("accepted a zero arena when the server is disabled")
	}
	if o, err := parseRunCommand([]string{"--", "tool"}); err != nil || o.hook != nil {
		t.Fatalf("omitting --hook overrode the daemon or user default: %+v, %v", o.hook, err)
	}
	for _, flag := range []string{"--hook", "--no-hook"} {
		o, err := parseRunCommand([]string{flag, "--hook-lib", "/some/lib", "--", "foo"})
		if err != nil || o.hook == nil || *o.hook != (flag == "--hook") || o.hookLib != "/some/lib" {
			t.Fatalf("parse %s = %+v,%v", flag, o, err)
		}
	}
}

func TestHookEnvJSONUsesWelcomeAndOverride(t *testing.T) {
	if !hookSupported() {
		t.Skip("no hook loader on this platform")
	}
	state, err := os.MkdirTemp("", "ov-hook-")
	if err != nil {
		t.Fatal(err)
	}
	defer os.RemoveAll(state)
	lib := filepath.Join(state, "lib")
	if err = os.WriteFile(lib, []byte("fixture"), 0600); err != nil {
		t.Fatal(err)
	}
	lib, err = filepath.EvalSymlinks(lib)
	if err != nil {
		t.Fatal(err)
	}
	t.Setenv("OVNFS_HOOK_LIB", "/old")
	t.Setenv(hookLoader(), "/old:/other")
	w := admin.Welcome{Mount: filepath.Join(state, "prefix"), State: state, HookSocket: hookSocket(state)}
	listener, err := admin.Listen(socketPath(state))
	if err != nil {
		t.Fatal(err)
	}
	defer listener.Close()
	server := admin.NewServer()
	server.Ready(w, nil, nil)
	go server.Serve(listener)
	c := cli{state: state, json: true, ctx: t.Context()}
	defer c.close()
	var b bytes.Buffer
	prior := stdout
	stdout = colorprofile.NewWriter(&b, nil)
	defer func() { stdout = prior }()
	if err := (&hookEnvCmd{Lib: lib}).Run(&c); err != nil {
		t.Fatal(err)
	}
	var r struct {
		Lib, Mount, Socket string
		Env                map[string]string
	}
	if err := json.Unmarshal(b.Bytes(), &r); err != nil {
		t.Fatal(err)
	}
	if r.Lib != lib || r.Mount != w.Mount || r.Socket != w.HookSocket || r.Env[hookLoader()] != lib+":/other" || r.Env["OVNFS_HOOK_EMPTY_DIR"] != hookEmptyDir(state) {
		t.Fatalf("incorrect exported environment: %s", b.Bytes())
	}
}

func TestNoHookChildKeepsOtherPreloadsAndDaemonSettings(t *testing.T) {
	t.Setenv("OVNFS_HOOK_LIB", "/hook.so")
	env := []string{hookLoader() + "=/before:/hook.so:/after", "OVNFS_HOOK_LIB=/hook.so", "OVNFS_HOOK_SOCK=/sock", "OVNFS_HOOK_CWD=/mount/lane", "OVNFS_HOOK_FDS=secret", "OVNFS_HOOK_SERVER=false", "OTHER=value"}
	want := []string{hookLoader() + "=/before:/after", "OVNFS_HOOK_LIB=/hook.so", "OVNFS_HOOK_SERVER=false", "OTHER=value"}
	if got := withoutHook(env); !slices.Equal(got, want) {
		t.Fatalf("native child inherited client state: %v", got)
	}
}

func TestHookEmptyDirRejectsPopulatedAnchor(t *testing.T) {
	state := t.TempDir()
	dir := hookEmptyDir(state)
	if err := os.Mkdir(dir, 0700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(dir, "keep"), []byte("existing"), 0600); err != nil {
		t.Fatal(err)
	}
	if err := prepareHookEmptyDir(state); err == nil {
		t.Fatal("accepted a nonempty kernel cwd")
	}
	if b, err := os.ReadFile(filepath.Join(dir, "keep")); err != nil || string(b) != "existing" {
		t.Fatalf("overwrote existing data: %q, %v", b, err)
	}
}

func TestHookStatusRows(t *testing.T) {
	rows := statusRows(api.Status{Proto: "hook", HookSocket: "/state/hook.sock", HookSessions: 2}, "client-build")
	for _, want := range [][2]string{{"proto", "hook:/state/hook.sock"}, {"hook socket", "/state/hook.sock (2 sessions)"}} {
		if !slices.Contains(rows, want) {
			t.Fatalf("missing %v in %v", want, rows)
		}
	}
}

func TestHookEnvShellRoundtrip(t *testing.T) {
	if runtime.GOOS == "windows" {
		t.Skip("Unix shell syntax")
	}
	vars := map[string]string{"OVNFS_HOOK_LIB": "/a'quote/lib", "OVNFS_HOOK_MOUNT": "/path with spaces"}
	loader := hookLoader()
	for _, shell := range []string{"sh", "bash", "zsh", "fish"} {
		t.Run(shell, func(t *testing.T) {
			exe, err := exec.LookPath(shell)
			if err != nil {
				t.Skipf("no %s", shell)
			}
			var script bytes.Buffer
			if shell == "fish" {
				script.WriteString("set -gx " + loader + " /other\n")
			} else {
				script.WriteString("export " + loader + "=/other\n")
			}
			for range 2 {
				if err := printHookEnv(&script, shell, vars); err != nil {
					t.Fatal(err)
				}
			}
			script.WriteString("printf '%s\\n' \"$" + loader + "\" \"$OVNFS_HOOK_MOUNT\"\n")
			if err := printHookEnv(&script, shell, nil); err != nil {
				t.Fatal(err)
			}
			script.WriteString("printf '%s\\n' \"$" + loader + "\" \"$OVNFS_HOOK_LIB\"\n")
			cmd := exec.CommandContext(context.Background(), exe, "-c", script.String())
			cmd.Env = unhookedEnv()
			b, err := cmd.Output()
			if err != nil || string(b) != "/a'quote/lib:/other\n/path with spaces\n/other\n\n" {
				t.Fatalf("%s roundtrip = %q,%v\n%s", shell, b, err, script.String())
			}
		})
	}
}

func TestVirtualCheckoutProgramNeverRequiresHostFile(t *testing.T) {
	mount := filepath.Join(t.TempDir(), "mount")
	dir := filepath.Join(mount, "lane")
	p, virtual, err := hookExecutable(mount, dir, "./missing-program")
	if !virtual || err != nil || p != filepath.Join(dir, "missing-program") {
		t.Fatalf("virtual command = %q,%t,%v", p, virtual, err)
	}
	if _, ok := virtualDir(mount, mount+"-other"+string(os.PathSeparator)+"lane"); ok {
		t.Fatal("prefix matched sibling")
	}
	t.Setenv("PWD", filepath.Join(dir, "sub"))
	if cwd, err := hookWorkingDirectory(mount); err != nil || !strings.HasSuffix(cwd, filepath.Join("lane", "sub")) {
		t.Fatalf("virtual cwd = %q,%v", cwd, err)
	}
}

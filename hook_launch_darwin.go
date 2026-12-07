package main

import (
	"debug/macho"
	"errors"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strconv"
	"strings"
)

// hookTrampoline locates an ordinary env installation that can load the hook.
func hookTrampoline(mount string) (string, error) {
	for _, name := range []string{"genv", "env"} {
		for _, dir := range filepath.SplitList(os.Getenv("PATH")) {
			if !filepath.IsAbs(dir) {
				continue
			}
			p, virtual, err := resolveHookPath(mount, filepath.Join(dir, name))
			if err == nil && !virtual {
				if _, err = eligibleHookExecutable(p); err == nil {
					return p, nil
				}
			}
		}
	}
	return "", errors.New("hook: executing a checkout program needs a preload-compatible env on PATH (e.g. Homebrew coreutils genv)")
}

func protectedHookPath(p string) bool {
	for _, prefix := range []string{"/System/", "/bin/", "/sbin/", "/usr/bin/", "/usr/sbin/", "/usr/libexec/", "/Library/Apple/"} {
		if strings.HasPrefix(p, prefix) {
			return true
		}
	}
	return false
}

// hookMachO returns the native architecture slice, leaving its owner to close the file.
func hookMachO(f *os.File) (*macho.File, error) {
	cpu := macho.CpuAmd64
	if runtime.GOARCH == "arm64" {
		cpu = macho.CpuArm64
	}
	fat, err := macho.NewFatFile(f)
	if err == nil {
		for _, a := range fat.Arches {
			if a.Cpu == cpu {
				return a.File, nil
			}
		}
		return nil, fmt.Errorf("no %s slice in %s", runtime.GOARCH, f.Name())
	}
	if !errors.Is(err, macho.ErrNotFat) {
		return nil, err
	}
	thin, err := macho.NewFile(f)
	if err == nil && thin.Cpu != cpu {
		return nil, fmt.Errorf("incompatible CPU in %s", f.Name())
	}
	return thin, err
}

// eligibleHookExecutable checks the original image without changing its signing policy.
func eligibleHookExecutable(p string) (string, error) {
	if protectedHookPath(p) {
		return "", fmt.Errorf("hook: protected executable %s cannot use the hook; select an ordinary user-installed tool", p)
	}
	f, err := os.Open(p)
	if err != nil {
		return "", err
	}
	defer f.Close()
	fi, err := f.Stat()
	if err != nil {
		return "", err
	}
	if !fi.Mode().IsRegular() || fi.Mode().Perm()&0111 == 0 || fi.Mode()&(os.ModeSetuid|os.ModeSetgid) != 0 {
		return "", fmt.Errorf("hook: not an eligible executable: %s", p)
	}
	m, err := hookMachO(f)
	if err != nil {
		return "", fmt.Errorf("hook: %s is not an eligible Mach-O executable: %w", p, err)
	}
	if m.Type != macho.TypeExec || m.Flags&4 == 0 || m.Segment("__RESTRICT") != nil {
		return "", fmt.Errorf("hook: static or restricted image %s", p)
	}
	cmd := exec.Command("/usr/bin/codesign", "-d", "--verbose=4", p)
	cmd.Env = []string{"LC_ALL=C"}
	out, err := cmd.CombinedOutput()
	text := string(out)
	if err != nil {
		if strings.Contains(text, "not signed at all") {
			return p, nil
		}
		return "", fmt.Errorf("hook: cannot inspect signature for %s: %s", p, strings.TrimSpace(text))
	}
	_, rest, ok := strings.Cut(text, "flags=0x")
	if !ok {
		return "", fmt.Errorf("hook: unknown code signing flags on %s", p)
	}
	end := strings.IndexFunc(rest, func(r rune) bool { return !(r >= '0' && r <= '9' || r >= 'a' && r <= 'f' || r >= 'A' && r <= 'F') })
	if end >= 0 {
		rest = rest[:end]
	}
	flags, err := strconv.ParseUint(rest, 16, 32)
	// Restricted, library-validated, platform and hardened binaries are not eligible.
	platform := false
	for line := range strings.SplitSeq(text, "\n") {
		if v, ok := strings.CutPrefix(line, "Platform identifier="); ok && strings.TrimSpace(v) != "0" {
			platform = true
		}
	}
	if err != nil || flags&(0x10|0x800|0x2000|0x10000|0x04000000) != 0 || platform {
		return "", fmt.Errorf("hook: code signing policy of %s does not permit library injection", p)
	}
	return p, nil
}

func checkHookLibrary(lib, target string) error {
	f, err := os.Open(lib)
	if err != nil {
		return err
	}
	defer f.Close()
	m, err := hookMachO(f)
	if err != nil {
		return fmt.Errorf("hook library: %w", err)
	}
	if m.Type != macho.TypeDylib {
		return fmt.Errorf("hook: not a dynamic library for %s: %s", target, lib)
	}
	return nil
}

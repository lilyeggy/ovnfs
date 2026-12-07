//go:build linux

package main

import (
	"debug/elf"
	"errors"
	"fmt"
	"os"

	"golang.org/x/sys/unix"
)

func hookTrampoline(string) (string, error) { return "/usr/bin/env", nil }

// eligibleHookExecutable rejects secure-execution and static ELF rather than
// accidentally serving a command through the kernel mount instead.
func eligibleHookExecutable(p string) (string, error) {
	info, err := os.Stat(p)
	if err != nil {
		return "", err
	}
	if info.Mode()&(os.ModeSetuid|os.ModeSetgid) != 0 {
		return "", fmt.Errorf("hook: cannot preload a setuid/setgid executable: %s", p)
	}
	n, err := unix.Getxattr(p, "security.capability", nil)
	if n > 0 {
		return "", fmt.Errorf("hook: cannot preload a capability-bearing executable: %s", p)
	}
	if err != nil && !errors.Is(err, unix.ENODATA) && !errors.Is(err, unix.ENOTSUP) {
		return "", err
	}
	f, err := elf.Open(p)
	if err != nil {
		return "", fmt.Errorf("hook: %s is not a dynamically linked ELF executable: %w", p, err)
	}
	defer f.Close()
	if f.Section(".note.go.buildid") != nil || f.Section(".gopclntab") != nil || f.Section(".go.buildinfo") != nil {
		return "", fmt.Errorf("hook: Linux Go executable %s uses raw filesystem syscalls; use a kernel mount", p)
	}
	for _, prog := range f.Progs {
		if prog.Type == elf.PT_INTERP {
			return p, nil
		}
	}
	return "", fmt.Errorf("hook: static executable %s does not support LD_PRELOAD", p)
}

func checkHookLibrary(lib, target string) error {
	l, err := elf.Open(lib)
	if err != nil {
		return fmt.Errorf("hook library: %w", err)
	}
	defer l.Close()
	f, err := elf.Open(target)
	if err != nil {
		return err
	}
	defer f.Close()
	if l.Type != elf.ET_DYN || l.Machine != f.Machine || l.Class != f.Class {
		return fmt.Errorf("hook: incompatible shared library %s for %s", lib, target)
	}
	return nil
}

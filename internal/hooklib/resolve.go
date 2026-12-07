// Package hooklib locates the platform hook library without linking it into Go.
package hooklib

import (
	"cmp"
	"crypto/sha256"
	"errors"
	"fmt"
	"io/fs"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"sync"
	"time"
)

var embeddedHash = sync.OnceValue(func() string { sum := sha256.Sum256(embeddedLib); return fmt.Sprintf("%x", sum[:8]) })

// Resolve finds a readable library or atomically extracts the binary's embedded copy.
func Resolve(stateDir, explicitOverride string) (string, error) {
	ext := "so"
	switch runtime.GOOS {
	case "darwin":
		ext = "dylib"
	case "linux":
	default:
		return "", errors.New("the SHM hook is supported on macOS and Linux only")
	}
	if p := cmp.Or(explicitOverride, os.Getenv("OVNFS_HOOK_LIB")); p != "" {
		return regular(p)
	}
	exe, err := os.Executable()
	if err != nil {
		return "", err
	}
	exe, err = filepath.EvalSymlinks(exe)
	if err != nil {
		return "", err
	}
	dir, name := filepath.Dir(exe), "libovnfs_hook."+ext
	for _, d := range []string{dir, filepath.Join(dir, "..", "lib"), filepath.Join(dir, "..", "hook", "build")} {
		p, err := regular(filepath.Join(d, name))
		if !errors.Is(err, fs.ErrNotExist) {
			return p, err
		}
	}
	if len(embeddedLib) != 0 {
		return extract(stateDir, ext, embeddedHash(), embeddedLib)
	}
	return "", fmt.Errorf("hook library %s not found; set OVNFS_HOOK_LIB, place it beside ovnfs, or build with 'make hook'", name)
}

func regular(p string) (string, error) {
	abs, err := filepath.Abs(p)
	if err != nil {
		return "", err
	}
	p, err = filepath.EvalSymlinks(abs)
	if err != nil {
		return "", err
	}
	info, err := os.Stat(p)
	if err != nil {
		return "", err
	}
	if !info.Mode().IsRegular() {
		return "", fmt.Errorf("hook library %s is not a regular file", p)
	}
	f, err := os.Open(p)
	if err != nil {
		return "", err
	}
	return p, f.Close()
}

func extract(state, ext, hash string, data []byte) (string, error) {
	dir, err := filepath.Abs(filepath.Join(state, "lib"))
	if err != nil {
		return "", err
	}
	path := filepath.Join(dir, "libovnfs_hook."+hash+"."+ext)
	if fi, err := os.Lstat(path); err == nil && fi.Mode().IsRegular() && fi.Size() == int64(len(data)) {
		return path, nil
	}
	if err := os.MkdirAll(dir, 0700); err != nil {
		return "", err
	}
	f, err := os.CreateTemp(dir, ".hook-*")
	if err != nil {
		return "", err
	}
	defer os.Remove(f.Name())
	_, err = f.Write(data)
	if err == nil {
		err = f.Chmod(0755)
	}
	err = errors.Join(err, f.Close())
	if err != nil {
		return "", err
	}
	if err := os.Rename(f.Name(), path); err != nil {
		return "", err
	}
	entries, _ := os.ReadDir(dir)
	cutoff := time.Now().Add(-24 * time.Hour)
	for _, e := range entries {
		h, ok := strings.CutPrefix(e.Name(), "libovnfs_hook.")
		if !ok {
			continue
		}
		h, ok = strings.CutSuffix(h, "."+ext)
		if !ok || h == hash || len(h) != 16 || strings.Trim(h, "0123456789abcdef") != "" {
			continue
		}
		if fi, err := e.Info(); err == nil && fi.Mode().IsRegular() && fi.ModTime().Before(cutoff) {
			_ = os.Remove(filepath.Join(dir, e.Name()))
		}
	}
	return path, nil
}

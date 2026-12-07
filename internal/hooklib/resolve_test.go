package hooklib

import (
	"os"
	"path/filepath"
	"runtime"
	"testing"
)

func TestOverrideIsAuthoritative(t *testing.T) {
	if runtime.GOOS != "linux" && runtime.GOOS != "darwin" {
		t.Skip("no loader on this platform")
	}
	dir := t.TempDir()
	a, b := filepath.Join(dir, "a"), filepath.Join(dir, "b")
	for _, p := range []string{a, b} {
		if err := os.WriteFile(p, []byte("library"), 0600); err != nil {
			t.Fatal(err)
		}
	}
	t.Setenv("OVNFS_HOOK_LIB", b)
	for _, tc := range []struct{ explicit, want string }{{a, a}, {"", b}} {
		got, err := Resolve(dir, tc.explicit)
		want, _ := filepath.EvalSymlinks(tc.want)
		if err != nil || got != want {
			t.Fatalf("Resolve(%q) = %q,%v, want %q", tc.explicit, got, err, want)
		}
	}
	if _, err := Resolve(dir, filepath.Join(dir, "missing")); err == nil {
		t.Fatal("bad explicit library fell back to env")
	}
	t.Setenv("OVNFS_HOOK_LIB", dir)
	if _, err := Resolve(dir, ""); err == nil {
		t.Fatal("accepted directory override")
	}
}

func TestExtractKeepsLiveLibraryInode(t *testing.T) {
	dir := t.TempDir()
	data := []byte("first")
	p, err := extract(dir, "so", "1111111111111111", data)
	if err != nil {
		t.Fatal(err)
	}
	f, err := os.Open(p)
	if err != nil {
		t.Fatal(err)
	}
	defer f.Close()
	before, err := f.Stat()
	if err != nil {
		t.Fatal(err)
	}
	if _, err := extract(dir, "so", "1111111111111111", data); err != nil {
		t.Fatal(err)
	}
	after, err := os.Stat(p)
	if err != nil || !os.SameFile(before, after) {
		t.Fatalf("cache hit replaced live inode: %v", err)
	}
	other, err := extract(dir, "so", "2222222222222222", []byte("next"))
	if err != nil || p == other {
		t.Fatalf("new content did not get new name: %q, %v", other, err)
	}
	got, err := os.ReadFile(p)
	if err != nil || string(got) != "first" {
		t.Fatalf("first version changed: %q, %v", got, err)
	}
}

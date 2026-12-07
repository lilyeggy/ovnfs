//go:build darwin || linux

package export_test

import (
	"os"
	"path/filepath"
	"testing"

	"github.com/stencil-hq/ovnfs/api"
	"github.com/stencil-hq/ovnfs/checkout"
	exportfs "github.com/stencil-hq/ovnfs/export"
)

func TestReadRouteLocalAndFenced(t *testing.T) {
	for _, frozen := range []bool{false, true} {
		state, source := t.TempDir(), t.TempDir()
		for _, dir := range []string{"local", "cache"} {
			if err := os.Mkdir(filepath.Join(source, dir), 0755); err != nil {
				t.Fatal(err)
			}
			if err := os.WriteFile(filepath.Join(source, dir, "data"), []byte("old"), 0644); err != nil {
				t.Fatal(err)
			}
		}
		alias := filepath.Join(source, "source-alias")
		if err := os.Link(filepath.Join(source, "local", "data"), alias); err != nil {
			t.Fatal(err)
		}
		r, err := checkout.Open(checkout.Config{State: state, Mount: t.TempDir(), FrozenLocal: frozen})
		if err != nil {
			t.Fatal(err)
		}
		t.Cleanup(func() { r.Close() })
		if _, err := r.New(t.Context(), api.NewArgs{Dir: source, Name: "co", Rules: []string{"local dir & local", "cache dir & cache"}}); err != nil {
			t.Fatal(err)
		}
		backend := exportfs.New(exportfs.NewRouter(r), state).SHM()
		for _, dir := range []string{"local", "cache"} {
			h, err := backend.Open("co/" + dir + "/data")
			if err != nil {
				t.Fatal(err)
			}
			d := backend.ReadRoute(h)
			if err := h.Close(); err != nil {
				t.Fatal(err)
			}
			if want := frozen && dir == "local"; (d.Path != "") != want {
				t.Fatalf("frozen=%v, %s: donor %q, want granted=%v", frozen, dir, d.Path, want)
			}
			if d.Path == "" {
				continue
			}
			if !d.Immutable {
				t.Fatal("private frozen local clone was not attested")
			}
			if err := os.WriteFile(alias, []byte("new"), 0644); err != nil {
				t.Fatal(err)
			}
			if got, err := os.ReadFile(d.Path); err != nil || string(got) != "old" {
				t.Fatalf("frozen local routed to changing source: %q, %v", got, err)
			}
		}
	}
}

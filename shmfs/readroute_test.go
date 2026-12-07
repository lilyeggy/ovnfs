//go:build darwin || linux

package shmfs

import (
	"encoding/binary"
	"math"
	"net"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"syscall"
	"testing"

	"github.com/stencil-hq/ovnfs/api"
	"github.com/stencil-hq/ovnfs/export"
	"golang.org/x/sys/unix"
)

// routeOpen sends a real OPEN; the caller can request inline or an otherwise
// ineligible access mode without mistaking plain attr completions for routes.
func (c *client) routeOpen(name string, flags uint32, sq uint16) (OvnfsCqe, OvnfsAttr) {
	c.t.Helper()
	copy(c.mem[c.base:], name)
	r := c.do(OvnfsSqe{Opcode: opOpen, DataOff: c.base, DataLen: 4096, Flags: sq | sqInplace, Aux0: flags, Aux2: uint32(len(name)), Aux3: 3968})
	a, _ := decode[OvnfsAttr](c.mem[c.base:])
	return r, a
}

// copyRoute is an independent reader of the wire (including non-UTF8 paths).
func copyRoute(r *OvnfsReadRoute, seq uint64) (d export.ReadDonor, epoch uint64, ok bool) {
	if seq == 0 || seq&1 != 0 || r.Seq.Load() != seq {
		return d, 0, false
	}
	d.FID, d.Dev, d.Ino, d.Size, d.MtimeNs = r.Fid.Load(), r.Dev.Load(), r.Ino.Load(), r.Size.Load(), int64(r.MtimeNs.Load())
	d.Immutable = seq&routeImmutableBit != 0
	epoch = r.Epoch.Load()
	n := r.PathLen.Load()
	var raw [960]byte
	if n > uint64(len(raw)) {
		return d, 0, false
	}
	for i := 0; i < int(n); i += 8 {
		binary.LittleEndian.PutUint64(raw[i:], r.PathWords[i/8].Load())
	}
	d.Path = string(raw[:n])
	return d, epoch, r.Seq.Load() == seq
}

func TestSHMReadRouteSource(t *testing.T) {
	f := stack(t)
	c := f.connect(t, nil)
	const name = "co/hello"
	ep := view[OvnfsEpochPage](c.epoch, 0)
	r, a := c.routeOpen(name, 0, sqWantAttr)
	seq := uint64(r.Aux)<<32 | uint64(r.EpochLo)
	d, epoch, ok := copyRoute(&ep.Routes[(a.Ino*0x9e3779b97f4a7c15)>>54], seq)
	if !ok || r.FlagsPhase&(cqReadRoute|cqImmutable|cqAttr|cqInline) != cqReadRoute|cqAttr || d.Immutable || d.FID != a.Ino || epoch != a.SlotAnyEpoch || d.Size != 3 || !filepath.IsAbs(d.Path) {
		t.Fatalf("no matching route: cqe=%+v donor=%+v epoch=%d valid=%v", r, d, epoch, ok)
	}
	info, err := os.Stat(d.Path)
	if err != nil {
		t.Fatal(err)
	}
	st := info.Sys().(*syscall.Stat_t)
	if d.Dev != uint64(st.Dev) || d.Ino != uint64(st.Ino) || d.MtimeNs != info.ModTime().UnixNano() {
		t.Fatalf("route did not describe the open donor: %+v, stat %+v", d, st)
	}
	next, _ := c.routeOpen(name, 0, sqWantAttr)
	if next.FlagsPhase&cqReadRoute == 0 || r.Aux != next.Aux || r.EpochLo != next.EpochLo {
		t.Fatal("hot OPEN evicted an identical route")
	}
	for _, tc := range []struct {
		flags uint32
		sq    uint16
	}{{0, sqInline | sqWantAttr}, {0, 0}, {oPath, sqWantAttr}} {
		reply, _ := c.routeOpen(name, tc.flags, tc.sq)
		if reply.FlagsPhase&cqReadRoute != 0 {
			t.Fatalf("unexpected route for %+v", tc)
		}
	}
	if err := os.WriteFile(d.Path, []byte("truncated? no, longer"), 0644); err != nil {
		t.Fatal(err)
	}
	read := func(want string) {
		t.Helper()
		reply := c.do(OvnfsSqe{Opcode: opRead, OFDID: r.ResVal, DataOff: c.base, DataLen: 16})
		if got := string(c.mem[c.base : c.base+reply.ResLen]); got != want {
			t.Fatalf("retained OFD returned %q; want %q", got, want)
		}
	}
	read("abc")
	if ep.SlotAnyEpoch[a.CheckoutSlot].Load() == epoch || ep.SlotTreeEpoch[a.CheckoutSlot].Load() == a.SlotTreeEpoch {
		t.Fatal("sticky switch to captured backing left a valid donor route")
	}
	if err := os.WriteFile(d.Path, []byte("xyz"), 0644); err != nil {
		t.Fatal(err)
	}
	if err := os.Chtimes(d.Path, info.ModTime(), info.ModTime()); err != nil {
		t.Fatal(err)
	}
	read("abc") // restoring the stamp cannot revive this OFD's old authorization
}

func TestSHMReadRouteCanonicalPath(t *testing.T) {
	f := stack(t)
	c := f.connect(t, nil)
	if err := f.e.Nodes().Symlink("hello", "co/link"); err != nil {
		t.Fatal(err)
	}
	for _, name := range []string{"co/link", "co/./hello", "co//hello"} {
		r, _ := c.routeOpen(name, 0, sqWantAttr)
		if r.FlagsPhase&cqReadRoute != 0 {
			t.Fatalf("route approved under non-final filter key %q", name)
		}
		read := c.do(OvnfsSqe{Opcode: opRead, OFDID: r.ResVal, DataOff: c.base, DataLen: 3})
		if got := string(c.mem[c.base : c.base+read.ResLen]); got != "abc" {
			t.Fatalf("%s read %q", name, got)
		}
	}
}

func TestSHMReadRouteFreeze(t *testing.T) {
	f := stack(t)
	c := f.connect(t, nil)
	r, a := c.routeOpen("co/hello", 0, sqWantAttr)
	if r.FlagsPhase&cqReadRoute == 0 {
		t.Fatal("expected captured source route")
	}
	ep := view[OvnfsEpochPage](c.epoch, 0)
	w, _ := c.routeOpen("co/hello", oRDWR, sqWantAttr)
	if w.FlagsPhase&cqReadRoute != 0 {
		t.Fatal("writable upper was routed")
	}
	copy(c.mem[c.base:], "new")
	c.do(OvnfsSqe{Opcode: opWrite, OFDID: w.ResVal, DataOff: c.base, DataLen: 3})
	upper, _ := c.routeOpen("co/hello", 0, sqWantAttr)
	if upper.FlagsPhase&cqReadRoute != 0 {
		t.Fatal("read-only OFD on writable upper was routed")
	}
	read := func(want string) {
		t.Helper()
		reply := c.do(OvnfsSqe{Opcode: opRead, OFDID: r.ResVal, DataOff: c.base, DataLen: 3})
		if got := string(c.mem[c.base : c.base+reply.ResLen]); got != want {
			t.Fatalf("open read: %q, want %q", got, want)
		}
	}
	read("abc") // copy-up did not rebind the already-open lower
	any, tree := ep.SlotAnyEpoch[a.CheckoutSlot].Load(), ep.SlotTreeEpoch[a.CheckoutSlot].Load()
	if _, err := f.reg.Snap(t.Context(), api.SnapArgs{Checkout: "co"}); err != nil {
		t.Fatal(err)
	}
	if ep.SlotAnyEpoch[a.CheckoutSlot].Load() == any || ep.SlotTreeEpoch[a.CheckoutSlot].Load() == tree {
		t.Fatal("freeze did not revoke cached data and attributes")
	}
	read("new") // a generation-aware OFD now follows the frozen copy-up
}

func TestSHMReadRouteFrozenLayer(t *testing.T) {
	f := stack(t)
	// Local-class upper files stay raw even after the snapshot is packed.
	if _, err := f.reg.New(t.Context(), api.NewArgs{Dir: t.TempDir(), Name: "parent", Rules: []string{"local *.log"}}); err != nil {
		t.Fatal(err)
	}
	// This fixture opens its registry before its server, without the
	// production Changed callback. Publish the checkout lifetimes explicitly.
	f.s.Changed("parent", true)
	b := f.s.b
	for _, name := range []string{"mapped.log", "linked.log"} {
		h, err := b.OpenFile("parent/"+name, os.O_CREATE|os.O_WRONLY, 0644)
		if err != nil {
			t.Fatal(err)
		}
		if _, err := h.Write([]byte("old")); err != nil {
			t.Fatal(err)
		}
		if err := h.Close(); err != nil {
			t.Fatal(err)
		}
	}
	if err := b.Link("parent/linked.log", "parent/alias.log"); err != nil {
		t.Fatal(err)
	}
	h, err := b.OpenFile("parent/mapped.log", os.O_RDWR, 0)
	if err != nil {
		t.Fatal(err)
	}
	fd, _, _, _, _, err := b.OpenMmapBacking(h, "parent/mapped.log", true)
	if err != nil {
		t.Fatal(err)
	}
	mem, err := unix.Mmap(int(fd.Fd()), 0, 3, unix.PROT_READ|unix.PROT_WRITE, unix.MAP_SHARED)
	fd.Close()
	h.Close()
	if err != nil {
		t.Fatal(err)
	}
	defer unix.Munmap(mem)
	if _, err := f.reg.Fork(t.Context(), api.ForkArgs{Checkout: "parent", Name: "child"}); err != nil {
		t.Fatal(err)
	}
	f.s.Changed("child", true)
	c := f.connect(t, nil)
	ep := view[OvnfsEpochPage](c.epoch, 0)
	for _, tc := range []struct {
		name  string
		flags uint32
	}{{"parent/mapped.log", 0}, {"child/mapped.log", cqReadRoute | cqImmutable}, {"child/linked.log", cqReadRoute}} {
		// Path resolution stats the leaf before OPEN. Seeing the first
		// hardlink retires the slot's old grants during that lookup.
		copy(c.mem[c.base:], tc.name)
		c.do(OvnfsSqe{Opcode: opStat, DataOff: c.base, DataLen: 4096, Aux2: uint32(len(tc.name)), Flags: sqInplace})
		r, a := c.routeOpen(tc.name, 0, sqWantAttr)
		if got := r.FlagsPhase & (cqReadRoute | cqImmutable); got != tc.flags {
			t.Fatalf("%s: route flags %#x, want %#x", tc.name, got, tc.flags)
		}
		if tc.flags == 0 {
			continue
		}
		seq := uint64(r.Aux)<<32 | uint64(r.EpochLo)
		d, _, ok := copyRoute(&ep.Routes[routeIndex(a.Ino)], seq)
		if !ok || d.Immutable != (tc.flags&cqImmutable != 0) {
			t.Fatalf("%s: wrong ticket %+v", tc.name, d)
		}
		copy(mem, "new")
		if data, err := os.ReadFile(d.Path); err != nil || string(data) != "old" {
			t.Fatalf("%s: retained mapping altered granted donor: %q, %v", tc.name, data, err)
		}
	}
}

func TestSHMReadRouteRejectsOldABI(t *testing.T) {
	f := stack(t)
	// v1 maps no routes, v2 has route rows but no change markers.
	for _, major := range []uint16{1, 2} {
		sock, err := net.DialUnix("unix", nil, &net.UnixAddr{Name: f.sock, Net: "unix"})
		if err != nil {
			t.Fatal(err)
		}
		c := client{t: t, c: sock}
		req := make([]byte, 32)
		le.PutUint16(req, major)
		le.PutUint32(req[8:], uint32(os.Geteuid()))
		rep, fds := c.ctrl(ctrlAttach, req)
		sock.Close()
		if le.Uint32(rep) != 22 || len(fds) != 0 {
			t.Fatalf("v%d client received attach: %x %v", major, rep, fds)
		}
	}
}

func routePair() (d1, d2 export.ReadDonor) {
	d1 = export.ReadDonor{FID: 1, Slot: 1, Life: 3, Dev: 17, Ino: 23, Size: 42, MtimeNs: -7, Path: "/\xff-long-1234567"}
	d2 = export.ReadDonor{FID: 2, Slot: 1, Life: 3, Dev: 21, Ino: 34, Size: 81, MtimeNs: 11, Path: "/short", Immutable: true}
	for routeIndex(d2.FID) != routeIndex(d1.FID) {
		d2.FID++
	}
	return
}

func routeAttr(d export.ReadDonor) OvnfsAttr {
	return OvnfsAttr{Ino: d.FID, Size: d.Size, CheckoutSlot: uint32(d.Slot), CheckoutLife: d.Life, SlotAnyEpoch: 11}
}

func TestReadRoutePublish(t *testing.T) {
	ep := new(OvnfsEpochPage)
	d, other := routePair()
	ep.SlotLife[d.Slot].Store(d.Life)
	ep.SlotAnyEpoch[d.Slot].Store(11)
	a := routeAttr(d)
	d.Path = "/" + strings.Repeat("q", 959)
	row := &ep.Routes[routeIndex(d.FID)]
	first := ep.publishRoute(a, d)
	got, _, ok := copyRoute(row, first)
	if !ok || got.Path != d.Path {
		t.Fatal("full-length path did not fit")
	}
	for _, p := range []string{d.Path + "x", "", "rel", "/zero\x00tail"} {
		bad := d
		bad.Path = p
		if ep.publishRoute(a, bad) != 0 || row.Seq.Load() != first {
			t.Fatalf("invalid path authorized or evicted row: %q", p)
		}
	}
	// A changed proof for identical bytes cannot revive the old capability.
	d.Immutable = true
	second := ep.publishRoute(a, d)
	d.Immutable = false
	if restored := ep.publishRoute(a, d); second == 0 || second == first || restored == 0 || restored == first || restored == second {
		t.Fatal("guarded and immutable OPENs reused a ticket")
	}
	next := ep.publishRoute(routeAttr(other), other)
	if _, _, ok := copyRoute(row, first); ok || next == 0 || next == first {
		t.Fatal("collision revived original ticket")
	}
	if restore := ep.publishRoute(a, d); restore == first || restore == 0 {
		t.Fatal("republication revived original ticket")
	}
	ep.SlotAnyEpoch[d.Slot].Add(1)
	if ep.publishRoute(a, d) != 0 {
		t.Fatal("stale snapshot published after mutation")
	}
	a.SlotAnyEpoch++
	ep.SetSlotLife(d.Slot, d.Life+1)
	a.SlotAnyEpoch = ep.SlotAnyEpoch[d.Slot].Load()
	if ep.publishRoute(a, d) != 0 {
		t.Fatal("retired lifetime published after reuse")
	}
	row.Seq.Store(math.MaxUint64 - 1)
	d.Life++
	a.CheckoutLife++
	if ep.publishRoute(a, d) != 0 || row.Seq.Load() != math.MaxUint64-1 {
		t.Fatal("exhausted row sequence wrapped")
	}
}

func TestReadRouteConcurrent(t *testing.T) {
	ep := new(OvnfsEpochPage)
	x, y := routePair()
	ep.SlotLife[x.Slot].Store(x.Life)
	ep.SlotAnyEpoch[x.Slot].Store(11)
	row := &ep.Routes[routeIndex(x.FID)]
	var wg sync.WaitGroup
	for _, d := range []export.ReadDonor{x, y, x, y} {
		wg.Go(func() {
			a := routeAttr(d)
			for range 1000 {
				seq := ep.publishRoute(a, d)
				got, epoch, ok := copyRoute(row, seq)
				if !ok {
					continue
				} // concurrent eviction is an ordinary miss
				got.Slot, got.Life = d.Slot, d.Life
				if got != d || epoch != a.SlotAnyEpoch {
					t.Errorf("torn accepted route: %+v (want %+v)", got, d)
					return
				}
			}
		})
	}
	wg.Wait()
}

func TestReadRouteMountBoundary(t *testing.T) {
	s := Server{opts: Options{Mount: "/tmp/co"}, routeMount: "/private/tmp/co"}
	for p, outside := range map[string]bool{"/private/tmp/co/f": false, "/tmp/co": false, "/tmp/co/f": false, "/tmp/co-other/f": true, "/outside": true} {
		if s.outsideMount(p) != outside {
			t.Errorf("outsideMount(%q) != %v", p, outside)
		}
	}
}

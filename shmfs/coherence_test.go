//go:build darwin || linux

package shmfs

import (
	"io"
	"os"
	"testing"

	"github.com/stencil-hq/ovnfs/api"
	"golang.org/x/sys/unix"
)

func TestSHMExportCoherence(t *testing.T) {
	f := stack(t)
	c := f.connect(t, nil)
	name := "co/hello"
	copy(c.mem[c.base:], name)
	stat := func() OvnfsAttr {
		copy(c.mem[c.base:], name)
		c.do(OvnfsSqe{Opcode: opStat, DataOff: c.base, DataLen: 4096, Aux2: uint32(len(name)), Flags: sqInplace})
		a, _ := decode[OvnfsAttr](c.mem[c.base:])
		return a
	}
	a := stat()
	ep := view[OvnfsEpochPage](c.epoch, 0)
	b := f.e.Nodes()
	file, err := b.OpenFile(name, os.O_WRONLY|os.O_APPEND, 0)
	if err != nil {
		t.Fatal(err)
	}
	if _, err = file.Write([]byte("def")); err != nil {
		t.Fatal(err)
	}
	file.Close()
	if ep.SlotAnyEpoch[a.CheckoutSlot].Load() == a.SlotAnyEpoch || ep.BucketEpoch[PathBucket(name)].Load() == a.BucketEpoch {
		t.Fatal("external write failed to invalidate cached attrs")
	}
	if a2 := stat(); a2.Size != 6 || a2.Ino != a.Ino {
		t.Fatalf("external mutation not visible: %+v", a2)
	}
	id := c.open(name, oRDWR)
	copy(c.mem[c.base:], "XYZ")
	c.do(OvnfsSqe{Opcode: opWrite, OFDID: id, DataOff: c.base, DataLen: 3})
	file, err = b.Open(name)
	if err != nil {
		t.Fatal(err)
	}
	got, err := io.ReadAll(file)
	file.Close()
	if string(got) != "XYZdef" || err != nil {
		t.Fatalf("mounted view read %q, %v", got, err)
	}
	f.s.Retire("co", uint16(a.CheckoutSlot))
	if ep.SlotLife[a.CheckoutSlot].Load() != 0 || ep.SlotTreeEpoch[a.CheckoutSlot].Load() == a.SlotTreeEpoch {
		t.Fatal("retired attrs remained valid")
	}
}
func TestSHMLeaseSurvivesForkAndFreeze(t *testing.T) {
	f := stack(t)
	a := f.connect(t, nil)
	id := a.open("co/hello", oRDWR)
	req := make([]byte, 40)
	le.PutUint64(req, a.id)
	le.PutUint64(req[8:], id)
	le.PutUint32(req[24:], unix.PROT_WRITE|unix.PROT_READ)
	le.PutUint32(req[28:], unix.MAP_SHARED)
	rep, fds := a.ctrl(ctrlGetMmap, req)
	if le.Uint32(rep) != 0 || len(fds) != 1 || le.Uint32(rep[4:]) != 2 {
		t.Fatalf("mmap reply %x fds=%d", rep, len(fds))
	}
	mmapID := le.Uint64(rep[8:])
	mapped, err := unix.Mmap(fds[0], 0, 3, unix.PROT_READ|unix.PROT_WRITE, unix.MAP_SHARED)
	unix.Close(fds[0])
	if err != nil {
		t.Fatal(err)
	}
	defer unix.Munmap(mapped)
	a.do(OvnfsSqe{Opcode: opClose, OFDID: id})
	retain := make([]byte, 24)
	le.PutUint64(retain, a.id)
	token, _ := a.ctrl(ctrlRetain, retain)
	child := f.connect(t, token[8:])
	release := func(c *client) {
		p := make([]byte, 16)
		le.PutUint64(p, c.id)
		le.PutUint64(p[8:], mmapID)
		rep, _ := c.ctrl(ctrlMmapRelease, p)
		if le.Uint32(rep) != 0 {
			t.Fatalf("release: %x", rep)
		}
	}
	release(a)
	copy(mapped, "one")
	for _, tc := range []struct{ name, after string }{{"first", "two"}, {"second", "end"}} {
		old := string(mapped)
		if _, err := f.reg.Fork(t.Context(), api.ForkArgs{Checkout: "co", Name: tc.name}); err != nil {
			t.Fatal(err)
		}
		copy(mapped, tc.after)
		file, err := f.e.Nodes().Open(tc.name + "/hello")
		if err != nil {
			t.Fatal(err)
		}
		data, err := io.ReadAll(file)
		file.Close()
		if err != nil || string(data) != old {
			t.Fatalf("mapped write leaked into %s: %q, %v", tc.name, data, err)
		}
	}
	release(child)
	f.s.leaseMu.Lock()
	defer f.s.leaseMu.Unlock()
	if f.s.leases[mmapID] != nil {
		t.Fatal("released mapping retained its sync descriptor")
	}
}

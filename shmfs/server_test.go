//go:build darwin || linux

package shmfs

import (
	"bytes"
	"context"
	"io"
	"net"
	"os"
	"path/filepath"
	"runtime"
	"slices"
	"sync/atomic"
	"testing"
	"time"
	"unsafe"

	"github.com/stencil-hq/ovnfs/api"
	"github.com/stencil-hq/ovnfs/checkout"
	"github.com/stencil-hq/ovnfs/export"
	"golang.org/x/sys/unix"
)

type fixture struct {
	s    *Server
	e    *export.Export
	reg  *checkout.Registry
	sock string
}

func stack(t *testing.T) *fixture {
	t.Helper()
	state := t.TempDir()
	mount := t.TempDir()
	lower := t.TempDir()
	if err := os.Mkdir(filepath.Join(lower, "base-dir"), 0755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(lower, "hello"), []byte("abc"), 0755); err != nil {
		t.Fatal(err)
	}
	reg, err := checkout.Open(checkout.Config{State: state, Mount: mount})
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { reg.Close() })
	if _, err = reg.New(t.Context(), api.NewArgs{Dir: lower, Name: "co"}); err != nil {
		t.Fatal(err)
	}
	e := export.New(export.NewRouter(reg), state)
	sock := filepath.Join(t.TempDir(), "hook.sock")
	if len(sock) > 90 {
		d, err := os.MkdirTemp("/tmp", "shm-test-")
		if err != nil {
			t.Fatal(err)
		}
		t.Cleanup(func() { os.RemoveAll(d) })
		sock = filepath.Join(d, "hook.sock")
	}
	server, err := Listen(sock, e, reg, Options{StateDir: state, Mount: mount, NumIOQPs: 1, ArenaSize: 1 << 20, KeepXattrs: true})
	if err != nil {
		t.Fatal(err)
	}
	stopped := make(chan error, 1)
	go func() { stopped <- server.Serve() }()
	t.Cleanup(func() {
		server.Close()
		if err := <-stopped; err != nil {
			t.Error(err)
		}
	})
	return &fixture{server, e, reg, sock}
}

type client struct {
	t          *testing.T
	c          *net.UnixConn
	id         uint64
	mem, epoch []byte
	wake       []*os.File
	seq        uint32
	base       uint32
}

func (c *client) ctrl(op uint16, body []byte) ([]byte, []int) {
	c.t.Helper()
	c.seq++
	c.c.SetDeadline(time.Now().Add(4 * time.Second))
	h := OvnfsCtrlHdr{Magic: CtrlMagic, Op: op, Seq: c.seq}
	if err := sendFrame(c.c, h, body, nil); err != nil {
		c.t.Fatal(err)
	}
	return c.recv(h)
}

func (c *client) recv(h OvnfsCtrlHdr) ([]byte, []int) {
	c.t.Helper()
	var raw [16]byte
	oob := make([]byte, unix.CmsgSpace(4*20))
	n, m, _, _, err := c.c.ReadMsgUnix(raw[:], oob)
	if err != nil {
		c.t.Fatal(err)
	}
	if _, err = io.ReadFull(c.c, raw[n:]); err != nil {
		c.t.Fatal(err)
	}
	rep, _ := decode[OvnfsCtrlHdr](raw[:])
	if rep.Seq != h.Seq || rep.Op != h.Op || rep.PayloadLen > maxControl {
		c.t.Fatalf("bad response header: %+v", rep)
	}
	out := make([]byte, rep.PayloadLen)
	if _, err = io.ReadFull(c.c, out); err != nil {
		c.t.Fatal(err)
	}
	var fds []int
	if m != 0 {
		msgs, err := unix.ParseSocketControlMessage(oob[:m])
		if err != nil {
			c.t.Fatal(err)
		}
		for _, msg := range msgs {
			v, err := unix.ParseUnixRights(&msg)
			if err != nil {
				c.t.Fatal(err)
			}
			fds = append(fds, v...)
		}
	}
	return out, fds
}

// Leave the entire attach reply in the kernel while unrelated AF_UNIX sockets
// close. On Darwin this can disconnect a socketpair whose only remaining
// reference to an endpoint is the one inside an in-flight SCM_RIGHTS message.
func TestSHMDelayedAttachReceipt(t *testing.T) {
	f := stack(t)
	conn, err := net.DialUnix("unix", nil, &net.UnixAddr{Name: f.sock, Net: "unix"})
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()
	h := OvnfsCtrlHdr{Magic: CtrlMagic, Op: ctrlAttach, Seq: 1}
	req := make([]byte, 32)
	le.PutUint16(req, ABIMajor)
	le.PutUint32(req[4:], uint32(os.Getpid()))
	le.PutUint32(req[8:], uint32(os.Geteuid()))
	if err := sendFrame(conn, h, req, nil); err != nil {
		t.Fatal(err)
	}
	raw, err := conn.SyscallConn()
	if err != nil {
		t.Fatal(err)
	}
	var ready int
	var pollErr error
	if err := raw.Control(func(fd uintptr) {
		ready, pollErr = unix.Poll([]unix.PollFd{{Fd: int32(fd), Events: unix.POLLIN}}, 4000)
	}); err != nil || pollErr != nil || ready != 1 {
		t.Fatalf("waiting for unread attach reply: %d, %v, %v", ready, pollErr, err)
	}

	pair, err := unix.Socketpair(unix.AF_UNIX, unix.SOCK_STREAM, 0)
	if err != nil {
		t.Fatal(err)
	}
	unix.Close(pair[0])
	unix.Close(pair[1])
	// Give the kernel time to process the socket teardown before recvmsg.
	time.Sleep(10 * time.Millisecond)
	c := client{t: t, c: conn}
	reply, fds := c.recv(h)
	for _, fd := range fds {
		defer unix.Close(fd)
	}
	if le.Uint32(reply) != 0 || len(fds) != 4 {
		t.Fatalf("attach: %x, %d fds", reply, len(fds))
	}
	var bell [1]byte
	for _, fd := range fds[2:] {
		if n, _, err := unix.Recvfrom(fd, bell[:], unix.MSG_DONTWAIT); err != unix.EAGAIN {
			t.Fatalf("unused wake socket must be connected and empty: recv = %d, %v", n, err)
		}
	}
}

func (f *fixture) connect(t *testing.T, token []byte) *client {
	t.Helper()
	c, err := net.DialUnix("unix", nil, &net.UnixAddr{Name: f.sock, Net: "unix"})
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { c.Close() })
	h := &client{t: t, c: c}
	p := make([]byte, 32)
	le.PutUint16(p, ABIMajor)
	le.PutUint32(p[4:], uint32(os.Getpid()))
	le.PutUint32(p[8:], uint32(os.Geteuid()))
	le.PutUint32(p[20:], 8)
	op := uint16(ctrlAttach)
	if token != nil {
		op = ctrlInherit
		p = append(p, token...)
	}
	reply, fds := h.ctrl(op, p)
	if le.Uint32(reply) != 0 || len(fds) != 4 {
		t.Fatalf("attach: %x %d fds", reply, len(fds))
	}
	h.id = le.Uint64(reply[8:])
	h.mem, err = unix.Mmap(fds[0], 0, int(le.Uint64(reply[16:])), unix.PROT_READ|unix.PROT_WRITE, unix.MAP_SHARED)
	if err != nil {
		t.Fatal(err)
	}
	header := view[OvnfsShmSuperblock](h.mem, 0)
	end := uint64(header.EpochOff) + uint64(header.EpochSize)
	controlsEnd := uint64(header.QPCtrlOff) + uint64(header.NumIOQPs+1)*uint64(header.QPCtrlStride)
	if header.EpochOff != PageAlign || header.EpochSize != epochSize || end > uint64(header.QPCtrlOff) || controlsEnd > uint64(header.RingsOff) || uint64(header.RingsOff)+uint64(header.RingsSize) > uint64(header.SlabOff) || uint64(header.SlabOff)+uint64(header.SlabSize) > uint64(len(h.mem)) {
		t.Fatalf("overlapping or invalid session geometry: epochEnd=%#x controlsEnd=%#x rings=%#x slab=%#x end=%#x", end, controlsEnd, header.RingsOff, header.SlabOff, len(h.mem))
	}
	var st unix.Stat_t
	if err := unix.Fstat(fds[1], &st); err != nil || st.Size != int64(header.EpochSize) {
		t.Fatalf("epoch fd size %d, advertised %d: %v", st.Size, header.EpochSize, err)
	}
	// Overlay the epoch fd on the session's reserved span just as the hook
	// does: a stale ring offset must not accidentally work in these tests.
	h.epoch = h.mem[header.EpochOff:end:end]
	if _, err := unix.MmapPtr(fds[1], 0, unsafe.Pointer(&h.epoch[0]), uintptr(len(h.epoch)), unix.PROT_READ, unix.MAP_SHARED|unix.MAP_FIXED); err != nil {
		t.Fatal(err)
	}
	if flags, err := unix.FcntlInt(uintptr(fds[1]), unix.F_GETFL, 0); err != nil || flags&unix.O_ACCMODE != unix.O_RDONLY {
		t.Fatalf("epoch FD not read-only: %x %v", flags, err)
	}
	unix.Close(fds[0])
	unix.Close(fds[1])
	for _, fd := range fds[2:] {
		h.wake = append(h.wake, os.NewFile(uintptr(fd), "test-wake"))
	}
	sh := view[OvnfsSlabHeader](h.mem, header.SlabOff)
	h.base = sh.DataStartOff
	t.Cleanup(func() {
		for _, fd := range h.wake {
			fd.Close()
		}
		unix.Munmap(h.mem)
	})
	return h
}
func TestSHMAbandonedAttach(t *testing.T) {
	f := stack(t)
	for _, action := range []string{"disconnect", "expire"} {
		t.Run(action, func(t *testing.T) {
			c := f.connect(t, nil) // No ring submissions or READY publication.
			if action == "disconnect" {
				c.c.Close()
			} else {
				f.s.mu.Lock()
				j := f.s.sessions[c.id]
				j.checkWakeReceipt(j.wakeDeadline)
				f.s.mu.Unlock()
			}
			fd := int(c.wake[0].Fd())
			ready, err := unix.Poll([]unix.PollFd{{Fd: int32(fd), Events: unix.POLLIN}}, 4000)
			if err != nil || ready != 1 {
				t.Fatalf("abandoned wake endpoint stayed open: %d, %v", ready, err)
			}
			var bell [1]byte
			if n, _, err := unix.Recvfrom(fd, bell[:], unix.MSG_DONTWAIT); n != 0 || err != nil {
				t.Fatalf("expected EOF on abandoned wake endpoint, got %d, %v", n, err)
			}
		})
	}
}

func (c *client) batch(sq []OvnfsSqe) []OvnfsCqe { return c.batchQP(1, sq) }
func (c *client) batchQP(qid uint32, sq []OvnfsSqe) []OvnfsCqe {
	c.t.Helper()
	header := view[OvnfsShmSuperblock](c.mem, 0)
	q := view[OvnfsQpCtrl](c.mem, header.QPCtrlOff+qid*header.QPCtrlStride)
	tail := q.SQTail.Load()
	for i, s := range sq {
		s.CID = uint32(i + 1)
		*view[OvnfsSqe](c.mem, q.SQRingOff+64*((tail+uint32(i))&q.SQMask)) = s
	}
	q.SQTail.Store(tail + uint32(len(sq)))
	if q.SQWakeState.CompareAndSwap(1, 0) {
		if _, err := c.wake[qid].Write(wakeup[:]); err != nil {
			c.t.Fatal(err)
		}
	}
	out := make([]OvnfsCqe, len(sq))
	until := time.Now().Add(4 * time.Second)
	for range sq {
		h := q.CQHead.Load()
		v := view[OvnfsCqe](c.mem, q.CQRingOff+32*(h&q.CQMask))
		phase := 1 ^ (h/(q.CQMask+1))&1
		for atomic.LoadUint32(&v.FlagsPhase)&1 != phase {
			if time.Now().After(until) {
				c.t.Fatalf("completion timeout at head %d", h)
			}
			runtime.Gosched()
		}
		out[v.CID-1] = *v
		q.CQHead.Store(h + 1)
	}
	return out
}
func (c *client) do(s OvnfsSqe) OvnfsCqe {
	c.t.Helper()
	r := c.batch([]OvnfsSqe{s})[0]
	if r.Status != 0 {
		c.t.Fatalf("op %x failed %d", s.Opcode, r.Status)
	}
	return r
}
func (c *client) open(p string, flags uint32) uint64 {
	copy(c.mem[c.base:], p)
	return c.do(OvnfsSqe{Opcode: opOpen, Aux0: flags, Aux2: uint32(len(p)), DataOff: c.base, DataLen: 4096, Flags: sqWantAttr | sqInplace}).ResVal
}
func TestSHMRing(t *testing.T) {
	f := stack(t)
	c := f.connect(t, nil)
	p := "co/hello"
	copy(c.mem[c.base:], p)
	r := c.batch([]OvnfsSqe{{Opcode: opOpen, Flags: sqLink | sqInplace | sqInline, Aux2: uint32(len(p)), Aux3: 128, DataOff: c.base, DataLen: 4096}, {Opcode: opRead, Flags: sqLink | sqPrevOFD, DataOff: 0xfffffff0, DataLen: 80}, {Opcode: opClose, Flags: sqPrevOFD | sqRunOnErr}})
	if r[0].Status != 0 || r[0].FlagsPhase&(cqEOF|cqInline|cqAttr) != cqEOF|cqInline|cqAttr || r[0].ResLen != 3 || string(c.mem[c.base+128:c.base+131]) != "abc" || r[1].Status != 22 || r[2].Status != 0 || f.s.ActiveOFDs() != 0 {
		t.Fatalf("inline/error/cleanup chain: %+v", r)
	}
	id := c.open(p, oRDWR)
	sgl := view[OvnfsSlabHeader](c.mem, view[OvnfsShmSuperblock](c.mem, 0).SlabOff).SGLArenaOff
	segs := unsafe.Slice(view[OvnfsSglDesc](c.mem, sgl), 2)
	segs[0] = OvnfsSglDesc{DataOff: c.base, Len: 1}
	segs[1] = OvnfsSglDesc{DataOff: c.base + 4096, Len: 2}
	for range 20 {
		c.do(OvnfsSqe{Opcode: opRead, OFDID: id, DataOff: sgl, DataLen: 3, Aux0: 2, Flags: sqSGL})
		if c.mem[c.base] != 'a' || !bytes.Equal(c.mem[c.base+4096:c.base+4098], []byte("bc")) {
			t.Fatal("wrong wraparound SGL data")
		}
	}
	segs[1].DataOff = 0xfffffffe
	r = c.batch([]OvnfsSqe{{Opcode: opWrite, OFDID: id, DataOff: sgl, DataLen: 3, Aux0: 2, Flags: sqSGL}})
	if r[0].Status != 22 {
		t.Fatalf("overflow descriptor: %+v", r)
	}
	c.do(OvnfsSqe{Opcode: opClose, OFDID: id})
}
func TestSHMSharedOFD(t *testing.T) {
	f := stack(t)
	a := f.connect(t, nil)
	id := a.open("co/hello", 0)
	a.do(OvnfsSqe{Opcode: opRead, OFDID: id, Flags: sqCurOff, DataOff: a.base, DataLen: 1})
	p := make([]byte, 24)
	le.PutUint64(p, a.id)
	tok, _ := a.ctrl(ctrlRetain, p)
	a.do(OvnfsSqe{Opcode: opClose, OFDID: id})
	b := f.connect(t, tok[8:])
	r := b.do(OvnfsSqe{Opcode: opRead, OFDID: id, Flags: sqCurOff, DataOff: b.base, DataLen: 5})
	if r.ResLen != 2 || string(b.mem[b.base:b.base+2]) != "bc" {
		t.Fatalf("retained descriptor lost position: %+v", r)
	}
	if got := a.batch([]OvnfsSqe{{Opcode: opClose, OFDID: id}})[0].Status; got != 9 {
		t.Fatalf("parent closed child's OFD: %d", got)
	}
	b.do(OvnfsSqe{Opcode: opClose, OFDID: id})
}
func TestSHMLockSplitting(t *testing.T) {
	var locks lockTable
	var req OvnfsLockReq
	w := heldLock{owner: 1, pid: 100, start: 0, end: 100, kind: 1}
	ctx := context.Background()
	if err := locks.apply(ctx, 17, w, 4, false, &req); err != nil {
		t.Fatal(err)
	}
	w.start, w.end, w.kind = 10, 30, 2
	locks.apply(ctx, 17, w, 4, false, &req)
	w.owner = 2
	w.kind = 1
	if err := locks.apply(ctx, 17, w, 4, false, &req); err != nil {
		t.Fatalf("unlocked subrange %v", err)
	}
	w.start, w.end = 35, 36
	locks.apply(ctx, 17, w, 3, false, &req)
	if req.PID != 100 || req.Start != 30 || req.Len != 70 {
		t.Fatalf("GETLK after split: %+v", req)
	}
}

func TestSHMNamespaceDirectoryAndCopy(t *testing.T) {
	f := stack(t)
	c := f.connect(t, nil)
	base := c.base
	one := func(op uint16, name string, mode uint32) OvnfsCqe {
		copy(c.mem[base:], name)
		return c.do(OvnfsSqe{Opcode: op, DataOff: base, DataLen: uint32(len(name)), Aux1: mode, Aux2: uint32(len(name))})
	}
	pair := func(op uint16, a, b string) OvnfsCqe {
		copy(c.mem[base:], a+b)
		return c.do(OvnfsSqe{Opcode: op, DataOff: base, DataLen: uint32(len(a) + len(b)), Aux2: uint32(len(a)), Aux3: uint32(len(b))})
	}
	one(opMkdir, "co/dir", 0755)
	pair(opLink, "co/hello", "co/dir/link")
	pair(opSymlink, "co/dir/sym", "link")
	one(opAccess, "co/dir/sym", 0)
	pair(opRename, "co/dir/link", "co/dir/renamed")
	src := "co/hello"
	dst := "co/dir/copy"
	cr := OvnfsCopyRangeReq{SrcPathLen: uint32(len(src)), DstPathLen: uint32(len(dst))}
	put(c.mem[base:], &cr)
	copy(c.mem[base+32:], src+dst)
	if got := c.do(OvnfsSqe{Opcode: opCopyRange, Flags: 0, Aux0: 1, DataOff: base, DataLen: 32 + cr.SrcPathLen + cr.DstPathLen}).ResVal; got != 3 {
		t.Fatalf("clone copied %d bytes", got)
	}
	id := c.open("co/dir", oDirectory)
	r := c.do(OvnfsSqe{Opcode: opReaddir, OFDID: id, DataOff: base, DataLen: 4096, Aux0: 2})
	var names []string
	for b := c.mem[base : base+r.ResLen]; len(b) > 0; {
		d, _ := decode[OvnfsDirentBulk](b)
		names = append(names, string(b[144:144+d.NameLen]))
		b = b[d.RecLen:]
	}
	if !slices.Equal(names, []string{"copy", "renamed", "sym"}) {
		t.Fatalf("dir names %q", names)
	}
	seek := OvnfsSqe{Opcode: opSeek, OFDID: id, Aux1: 1, Offset: 3}
	c.do(seek)
	if got := c.batch([]OvnfsSqe{seek})[0].Status; got != 11 {
		t.Fatalf("competing cursor commit: %d", got)
	}
	one(opUnlink, dst, 0)
	one(opUnlink, "co/dir/sym", 0)
	one(opUnlink, "co/dir/renamed", 0)
	one(opRmdir, "co/dir", 0)
	c.do(OvnfsSqe{Opcode: opClose, OFDID: id})
}

func TestSHMXattrMetadataBatch(t *testing.T) {
	f := stack(t)
	c := f.connect(t, nil)
	p := "co/hello"
	b := c.base
	name := "user.note"
	val := "metadata"
	copy(c.mem[b:], p+name+val)
	sq := OvnfsSqe{Opcode: opSetxattr, DataOff: b, DataLen: uint32(len(p + name + val)), Aux2: uint32(len(p)), Aux3: uint32(len(name))}
	c.do(sq)
	sq.Opcode = opGetxattr
	sq.DataLen -= uint32(len(val))
	if got := c.do(sq).ResLen; got != uint32(len(val)) {
		t.Fatalf("xattr size %d", got)
	}
	sq.MetaOff = b + 4096
	sq.MetaLen = 4096
	c.do(sq)
	if got := string(c.mem[b+4096 : b+4096+uint32(len(val))]); got != val {
		t.Fatalf("xattr value %q", got)
	}
	sq.MetaOff = 0
	sq.MetaLen = 0
	sq.Opcode = opRemovexattr
	c.do(sq)
	sq.Opcode = opGetxattr
	if got := c.batch([]OvnfsSqe{sq})[0].Status; got != 61 {
		t.Fatalf("removed attribute: %d", got)
	}
	v := OvnfsSetattrReq{Valid: 1 | 8, Mode: 0640, Size: 9}
	put(c.mem[b:], &v)
	copy(c.mem[b+64:], p)
	c.do(OvnfsSqe{Opcode: opSetattr, DataOff: b, DataLen: 64 + uint32(len(p)), Aux2: uint32(len(p))})
	req := c.mem[b : b+256]
	clear(req)
	le.PutUint32(req, 2)
	pos := 8
	for _, p := range []string{p, "co/missing"} {
		le.PutUint16(req[pos:], uint16(len(p)))
		copy(req[pos+4:], p)
		pos += (len(p) + 7) &^ 3
	}
	r := c.do(OvnfsSqe{Opcode: opBatchStat, DataOff: b, DataLen: uint32(pos), MetaOff: b + 4096, MetaLen: 272})
	a, _ := decode[OvnfsAttr](c.mem[b+4104:])
	if r.ResLen != 2 || a.Size != 9 || a.Mode&0777 != 0640 || le.Uint32(c.mem[b+4096+136:]) != 2 {
		t.Fatalf("batch attr %+v, status %d", a, le.Uint32(c.mem[b+4096+136:]))
	}
}

func TestSHMAsyncFIFOAndPrivateGeometry(t *testing.T) {
	f := stack(t)
	c := f.connect(t, nil)
	id := c.open("co/hello", oRDWR)
	sq := make([]OvnfsSqe, 8)
	for i := range sq {
		off := c.base + 4096 + uint32(i)
		c.mem[off] = byte('0' + i)
		sq[i] = OvnfsSqe{Opcode: opWrite, OFDID: id, DataOff: off, DataLen: 1, Flags: sqAsync}
	}
	for _, r := range c.batch(sq) {
		if r.Status != 0 || r.ResLen != 1 {
			t.Fatalf("async write: %+v", r)
		}
	}
	c.do(OvnfsSqe{Opcode: opRead, OFDID: id, DataOff: c.base, DataLen: 1})
	if c.mem[c.base] != '7' {
		t.Fatalf("overlapping writes completed out of submission order: %q", c.mem[c.base])
	}
	h := view[OvnfsShmSuperblock](c.mem, 0)
	h.MaxIOBytes = ^uint32(0)
	sh := view[OvnfsSlabHeader](c.mem, h.SlabOff)
	sh.DataStartOff = 0
	r := c.batch([]OvnfsSqe{{Opcode: opRead, OFDID: id, DataOff: h.QPCtrlOff, DataLen: 4}})[0]
	if r.Status != 22 {
		t.Fatalf("server trusted overwritten geometry: %+v", r)
	}
}
func TestSHMExecDescriptorAndTokenCancel(t *testing.T) {
	f := stack(t)
	c := f.connect(t, nil)
	id := c.open("co/hello", 0)
	name := "co/hello"
	copy(c.mem[c.base:], name)
	c.do(OvnfsSqe{Opcode: opUnlink, DataOff: c.base, DataLen: uint32(len(name)), Aux2: uint32(len(name))})
	req := make([]byte, 32)
	le.PutUint64(req, c.id)
	le.PutUint64(req[8:], id)
	le.PutUint32(req[24:], 1)
	rep, fds := c.ctrl(ctrlExec, req)
	if le.Uint32(rep) != 0 || len(fds) != 1 {
		t.Fatalf("unlinked fexec reply %x (%d descriptors)", rep, len(fds))
	}
	bin := os.NewFile(uintptr(fds[0]), "exec")
	defer bin.Close()
	body, err := io.ReadAll(bin)
	if err != nil || string(body) != "abc" {
		t.Fatalf("materialized wrong inode %q %v", body, err)
	}
	info, err := bin.Stat()
	if err != nil || info.Mode().Perm() != 0500 {
		t.Fatalf("exec mode %v %v", info, err)
	}
	retain := make([]byte, 32)
	le.PutUint64(retain, c.id)
	le.PutUint32(retain[12:], 1)
	le.PutUint64(retain[24:], id)
	reply, _ := c.ctrl(ctrlRetain, retain)
	if le.Uint32(reply) != 0 {
		t.Fatalf("retain: %x", reply)
	}
	c.do(OvnfsSqe{Opcode: opClose, OFDID: id})
	if f.s.ActiveOFDs() != 1 {
		t.Fatal("retained description disappeared")
	}
	cancel, _ := c.ctrl(ctrlCancel, reply[8:])
	if le.Uint32(cancel) != 0 || f.s.ActiveOFDs() != 0 {
		t.Fatalf("cancel: %x, %d live", cancel, f.s.ActiveOFDs())
	}
}

func TestSHMCancelBlockedLockAndCrash(t *testing.T) {
	f := stack(t)
	a := f.connect(t, nil)
	b := f.connect(t, nil)
	first := a.open("co/hello", oRDWR)
	second := b.open("co/hello", oRDWR)
	a.do(OvnfsSqe{Opcode: opLock, Aux0: 1, OFDID: first})
	done := make(chan uint32, 1)
	go func() { done <- b.batch([]OvnfsSqe{{Opcode: opLock, OFDID: second, Aux0: 1}})[0].Status }()
	until := time.Now().Add(2 * time.Second)
	for {
		r := b.batchQP(0, []OvnfsSqe{{Opcode: opCancel, Aux0: 1, Aux1: 1}})[0]
		if r.Status == 0 {
			break
		}
		if r.Status != 2 || time.Now().After(until) {
			t.Fatalf("blocked lock not cancelable: %d", r.Status)
		}
		runtime.Gosched()
	}
	if rc := <-done; rc != 125 {
		t.Fatalf("canceled FLOCK status %d", rc)
	}
	a.c.Close()
	for f.s.Sessions() != 1 && time.Now().Before(until) {
		runtime.Gosched()
	}
	if kept := f.s.ActiveOFDs(); kept != 1 {
		t.Fatalf("crashed holder leaked: %d OFDs", kept)
	}
	b.do(OvnfsSqe{Opcode: opLock, Aux0: 1, Aux1: 1, OFDID: second})
	r := b.batchQP(0, []OvnfsSqe{{Opcode: opFlush}, {Opcode: opStats, DataOff: b.base, DataLen: 24}})
	if r[0].Status != 0 || r[1].Status != 0 || le.Uint64(b.mem[b.base+16:]) != 1 {
		t.Fatalf("stats after crash %+v", r)
	}
}

func TestSHMPositionedIOAllocations(t *testing.T) {
	f := stack(t)
	c := f.connect(t, nil)
	id := c.open("co/hello", oRDWR)
	f.s.mu.Lock()
	j := f.s.sessions[c.id]
	f.s.mu.Unlock()
	o, err := j.acquire(id)
	if err != nil {
		t.Fatal(err)
	}
	defer f.s.ofds.drop(id, 1)
	q := &j.queues[1]
	for _, op := range []uint16{opRead, opWrite} {
		s := OvnfsSqe{Opcode: op, OFDID: id, DataOff: c.base, DataLen: 3}
		buf := j.mem[c.base : c.base+3]
		base := testing.AllocsPerRun(32, func() {
			if op == opRead {
				_, err = o.file.ReadAt(buf, 0)
			} else {
				_, err = o.file.(io.WriterAt).WriteAt(buf, 0)
			}
			if err != nil {
				t.Fatal(err)
			}
		})
		hot := testing.AllocsPerRun(32, func() {
			r := q.execute(s, nil)
			if r.Status != 0 || r.ResLen != 3 {
				t.Fatal(r)
			}
		})
		if hot > base {
			t.Errorf("%s: transport added %.1f heap allocations per I/O (backend %.1f)", opNames[op], hot-base, base)
		}
	}
}

func TestSHMOpenedDirectoriesAndAbsoluteLinks(t *testing.T) {
	f := stack(t)
	c := f.connect(t, nil)
	for _, flags := range []uint32{0, oDirectory} {
		id := c.open("co/base-dir", flags)
		c.do(OvnfsSqe{Opcode: opFsync, OFDID: id})
		if got := c.do(OvnfsSqe{Opcode: opReaddir, OFDID: id, DataOff: c.base, DataLen: 4096}); got.FlagsPhase&cqEOF == 0 || got.Aux != 0 {
			t.Fatalf("unexpected lower dir listing %+v", got)
		}
		c.do(OvnfsSqe{Opcode: opClose, OFDID: id})
	}
	if e := f.e.Nodes().Symlink(f.s.opts.Mount+"/co/hello", "co/via"); e != nil {
		t.Fatal(e)
	}
	id := c.open("co/via", 0)
	c.do(OvnfsSqe{Opcode: opRead, OFDID: id, DataOff: c.base, DataLen: 3})
	if string(c.mem[c.base:c.base+3]) != "abc" {
		t.Fatal("absolute mount symlink missed virtual target")
	}
	name := "co/out"
	target := filepath.Join(t.TempDir(), "real")
	if e := os.WriteFile(target, []byte("host"), 0644); e != nil {
		t.Fatal(e)
	}
	if e := f.e.Nodes().Symlink(target, name); e != nil {
		t.Fatal(e)
	}
	copy(c.mem[c.base:], name)
	r := c.batch([]OvnfsSqe{{Opcode: opOpen, DataOff: c.base, DataLen: uint32(len(name)), Aux2: uint32(len(name))}})[0]
	if r.Status != 18 {
		t.Fatalf("daemon followed an external symlink: %+v", r)
	}
}

func TestSHMProtocolDisconnect(t *testing.T) {
	f := stack(t)
	sock, err := net.DialUnix("unix", nil, &net.UnixAddr{Name: f.sock, Net: "unix"})
	if err != nil {
		t.Fatal(err)
	}
	defer sock.Close()
	invalid := &client{t: t, c: sock}
	p := make([]byte, 32)
	le.PutUint16(p, ABIMajor)
	le.PutUint32(p[8:], uint32(os.Geteuid()))
	le.PutUint32(p[20:], 65)
	rep, fds := invalid.ctrl(ctrlAttach, p)
	if le.Uint32(rep) != 22 || len(fds) != 0 || f.s.Sessions() != 0 {
		t.Fatalf("invalid queue depth accepted: %x %v", rep, fds)
	}
	c := f.connect(t, nil)
	c.open("co/hello", 0)
	header := view[OvnfsShmSuperblock](c.mem, 0)
	q := view[OvnfsQpCtrl](c.mem, header.QPCtrlOff+header.QPCtrlStride)
	q.SQTail.Store(q.SQHead.Load() + q.SQMask + 2)
	if q.SQWakeState.CompareAndSwap(1, 0) {
		c.wake[1].Write(wakeup[:])
	}
	c.c.SetReadDeadline(time.Now().Add(2 * time.Second))
	var buf [1]byte
	if _, err := c.c.Read(buf[:]); err != io.EOF {
		t.Fatalf("corrupt queue not disconnected: %v", err)
	}
	until := time.Now().Add(time.Second)
	for f.s.Sessions() != 0 && time.Now().Before(until) {
		runtime.Gosched()
	}
	if f.s.Sessions() != 0 || f.s.ActiveOFDs() != 0 {
		t.Fatal("corrupt session retained resources")
	}
}

//go:build darwin || linux

package shmfs

import (
	"context"
	"encoding/binary"
	"io"
	"net"
	"os"
	"runtime"
	"sync"
	"sync/atomic"
	"time"

	"golang.org/x/sys/unix"
)

var le = binary.LittleEndian

const maxControl = 65536
const controlTimeout = 10 * time.Second

type session struct {
	s         *Server
	id        uint64
	pid       int32
	ctx       context.Context
	cancel    context.CancelFunc
	conn      *net.UnixConn
	once      sync.Once
	mem       []byte
	header    *OvnfsShmSuperblock
	g         geometry
	queues    []queue
	workers   sync.WaitGroup
	pool      chan workItem
	poolSize  atomic.Uint32
	poolLimit uint32
	omu       sync.Mutex
	owned     map[uint64]uint64
	mapped    map[uint64]bool
	cMu       sync.Mutex
	blocked   map[uint64]context.CancelFunc

	wakePending  atomic.Bool
	wakeDeadline time.Time
	wakeFiles    []*os.File
}

func response(n int, err error) []byte { p := make([]byte, n); le.PutUint32(p, errno(err)); return p }
func recvFrame(c *net.UnixConn) (h OvnfsCtrlHdr, p []byte, err error) {
	var header [16]byte
	n, _, flags, _, err := c.ReadMsgUnix(header[:], nil)
	if err != nil {
		return h, nil, err
	}
	if n == 0 {
		return h, nil, io.EOF
	}
	if flags&unix.MSG_CTRUNC != 0 {
		return h, nil, unix.EINVAL
	}
	if _, err = io.ReadFull(c, header[n:]); err != nil {
		return h, nil, err
	}
	h, _ = decode[OvnfsCtrlHdr](header[:])
	if h.Magic != CtrlMagic || h.PayloadLen > maxControl || h.Flags != 0 {
		return h, nil, unix.EINVAL
	}
	p = make([]byte, h.PayloadLen)
	_, err = io.ReadFull(c, p)
	return
}
func sendFrame(c *net.UnixConn, h OvnfsCtrlHdr, p []byte, fds []int) error {
	h.PayloadLen = uint32(len(p))
	msg := append(bytesOf(&h), p...)
	var rights []byte
	if len(fds) > 0 {
		rights = unix.UnixRights(fds...)
	}
	n, _, err := c.WriteMsgUnix(msg, rights, nil)
	if err != nil {
		return err
	}
	for n < len(msg) {
		m, err := c.Write(msg[n:])
		if err != nil {
			return err
		}
		if m == 0 {
			return io.ErrShortWrite
		}
		n += m
	}
	return nil
}
func (s *Server) control(c *net.UnixConn) {
	var j *session
	defer func() {
		if j != nil {
			j.close()
		}
	}()
	c.SetReadDeadline(time.Now().Add(controlTimeout))
	for {
		h, p, err := recvFrame(c)
		if err != nil {
			return
		}
		var rep []byte
		var fds []int
		var transferred []*os.File
		end := false
		switch h.Op {
		case ctrlAttach, ctrlInherit:
			if j != nil {
				rep = response(32, unix.EBUSY)
				break
			}
			j, transferred, err = s.attach(c, p, h.Op == ctrlInherit)
			if err != nil {
				rep = response(32, err)
				end = true
				break
			}
			prefix := s.opts.Mount
			rep = make([]byte, 32+len(prefix))
			le.PutUint32(rep[4:], j.g.queues)
			le.PutUint64(rep[8:], j.id)
			le.PutUint64(rep[16:], uint64(j.g.end))
			le.PutUint32(rep[24:], uint32(copy(rep[32:], prefix)))
			fds = append(fds, int(transferred[0].Fd()), int(s.epochFile.Fd()))
			for _, f := range transferred[1:] {
				fds = append(fds, int(f.Fd()))
			}
			// Start users of wakeFiles only after taking the descriptor numbers.
			j.start(transferred[1:])
			transferred = transferred[:1]
			c.SetReadDeadline(time.Time{})
		case ctrlCancel:
			if len(p) != 16 {
				err = unix.EINVAL
			} else {
				err = s.consume(nil, [16]byte(p), false)
			}
			rep = response(8, err)
		default:
			if j == nil || len(p) < 8 || le.Uint64(p) != j.id {
				rep = response(8, unix.EBADF)
				break
			}
			switch h.Op {
			case ctrlRetain:
				if len(p) < 24 || uint64(le.Uint32(p[12:]))*8+24 != uint64(len(p)) {
					rep = response(24, unix.EINVAL)
					break
				}
				tok, err := j.retain(p[24:])
				rep = response(24, err)
				if err == nil {
					copy(rep[8:], tok[:])
				}
			case ctrlDetach:
				j.s.refresh()
				if len(p) != 16 {
					err = unix.EINVAL
				}
				rep = response(8, err)
				end = true
			case ctrlGetMmap, ctrlMmapSync, ctrlMmapRelease, ctrlExec:
				var file *os.File
				rep, file = j.handoff(h.Op, p)
				if file != nil {
					transferred = append(transferred, file)
					fds = append(fds, int(file.Fd()))
				}
			default:
				rep = response(8, unix.ENOSYS)
			}
		}
		c.SetWriteDeadline(time.Now().Add(controlTimeout))
		err = sendFrame(c, h, rep, fds)
		for _, f := range transferred {
			f.Close()
		}
		if err != nil || end {
			return
		}
	}
}

// regionBudget bounds the session regions mapped at once. A region is
// address space, not memory: its pages exist once a client uses them, and a
// parallel build attaches a process per job, each twice across its exec. At
// the default geometry this admits about a thousand sessions before new
// ones get the smallest region.
const regionBudget = 16 << 30

func (s *Server) attach(c *net.UnixConn, p []byte, inherit bool) (*session, []*os.File, error) {
	want := 32
	if inherit {
		want = 48
	}
	if len(p) != want || le.Uint16(p) != ABIMajor || le.Uint16(p[2:]) > ABIMinor {
		return nil, nil, unix.EINVAL
	}
	pid := le.Uint32(p[4:])
	if le.Uint32(p[8:]) != uint32(os.Geteuid()) {
		return nil, nil, unix.EPERM
	}
	n, d, mb := le.Uint32(p[16:]), le.Uint32(p[20:]), le.Uint32(p[24:])
	if n == 0 {
		n = uint32(s.opts.NumIOQPs)
	}
	if d == 0 {
		d = 256
	}
	if d < 2 || d > 4096 || d&(d-1) != 0 {
		return nil, nil, unix.EINVAL
	}
	sz := s.opts.ArenaSize
	if mb != 0 {
		sz = min(int64(mb)<<20, sz)
	}
	g := layout(min(n, 16), d, uint32(sz))
	s.mu.Lock()
	if int64(g.end) > regionBudget-s.bytes {
		g = layout(1, min(d, 256), 1<<20)
	}
	if s.closed || int64(g.end) > regionBudget-s.bytes {
		s.mu.Unlock()
		return nil, nil, unix.ENOSPC
	}
	s.bytes += int64(g.end)
	s.mu.Unlock()
	ctx, cancel := context.WithCancel(context.Background())
	j := &session{s: s, id: s.ids.Add(1), pid: int32(pid), ctx: ctx, cancel: cancel, conn: c, g: g, queues: make([]queue, g.queues+1), pool: make(chan workItem), poolLimit: uint32(min(runtime.GOMAXPROCS(0)*2, 32)), mapped: make(map[uint64]bool), owned: make(map[uint64]uint64)}
	mem, file, err := backing(s.dir, int(g.end), false)
	j.mem = mem
	if err != nil {
		j.close()
		return nil, nil, err
	}
	files := []*os.File{file}
	fail := func(err error) (*session, []*os.File, error) {
		for _, f := range files {
			f.Close()
		}
		j.close()
		return nil, nil, err
	}
	for i := range j.queues {
		pair, err := socketPair()
		if err != nil {
			return fail(err)
		}
		client := os.NewFile(uintptr(pair[1]), "wake-client")
		files = append(files, client)
		srv := os.NewFile(uintptr(pair[0]), "wake-daemon")
		j.queues[i].wake, err = net.FileConn(srv)
		srv.Close()
		if err != nil {
			return fail(err)
		}
	}
	j.initRegion(pid)
	if inherit {
		if err := s.consume(j, [16]byte(p[32:]), le.Uint32(p[28:])&inheritKeepToken != 0); err != nil {
			return fail(err)
		}
	}
	return j, files, nil
}

func (j *session) start(wakeFiles []*os.File) {
	j.wakeFiles = wakeFiles
	j.wakeDeadline = time.Now().Add(controlTimeout)
	j.wakePending.Store(true)
	j.s.mu.Lock()
	j.s.sessions[j.id] = j
	j.s.mu.Unlock()
	for i := range j.queues {
		j.workers.Go(j.queues[i].run)
	}
}

// On Darwin, closing the last installed copy of a socketpair endpoint while
// its SCM_RIGHTS message is in flight can give the receiver a defunct socket.
// A submission in this session's ring proves recvmsg installed all the rights.
func (j *session) releaseWakeFiles() {
	if j.wakePending.Load() && j.wakePending.CompareAndSwap(true, false) {
		for _, f := range j.wakeFiles {
			f.Close()
		}
		j.wakeFiles = nil
	}
}

// An idle hook also acknowledges via its mapped header. Bound the outstanding
// rights if a peer never reads its attach reply (including a blocked sendmsg).
func (j *session) checkWakeReceipt(now time.Time) {
	if j.wakePending.Load() {
		state := &j.header.ClientState
		if state.Load() == 1 {
			j.releaseWakeFiles()
		} else if !now.Before(j.wakeDeadline) {
			// Arbitrate timeout against a client publishing READY. A delayed
			// fork child must not start using leases after we have revoked them.
			if state.CompareAndSwap(0, 3) || state.Load() != 1 {
				j.conn.Close()
			}
		}
	}
}

func (j *session) close() {
	j.once.Do(func() {
		j.cancel()
		j.releaseWakeFiles()
		if j.header != nil {
			j.header.DaemonState.Store(3)
		}
		for i := range j.queues {
			if c := j.queues[i].wake; c != nil {
				c.Close()
			}
		}
		j.workers.Wait()
		j.releaseLeases()
		j.s.refresh()
		j.s.ofds.locks.releaseSession(j.id)
		for id, n := range j.owned {
			j.s.ofds.drop(id, n)
		}
		j.s.mu.Lock()
		delete(j.s.sessions, j.id)
		j.s.bytes -= int64(j.g.end)
		j.s.mu.Unlock()
		if j.mem != nil {
			unix.Munmap(j.mem)
		}
	})
}

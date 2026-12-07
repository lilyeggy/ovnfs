//go:build darwin || linux

package shmfs

import (
	"context"
	"crypto/rand"
	"math"
	"os"
	"sync"
	"sync/atomic"
	"time"

	"github.com/go-git/go-billy/v5"
	"golang.org/x/sys/unix"
)

type ofd struct {
	sizeMu          sync.Mutex
	size, sizeEpoch atomic.Uint64
	id, fid         uint64
	refs            uint64
	slot            uint16
	life            uint32
	path            string
	mode            os.FileMode
	openFlags       uint32
	file            billy.File
	appendFile      billy.File
	flags           atomic.Uint32
	ioMu            sync.RWMutex
	offset          int64
	list            []dirItem
	listFlags       uint32
	ticket, serving uint64
	order           sync.Cond
}
type dirItem struct {
	name string
	attr OvnfsAttr
}
type shard struct {
	sync.Mutex
	items map[uint64]*ofd
}

// OFDTable shares descriptor identities and offsets across dup, fork and exec.
type OFDTable struct {
	appends [64]sync.Mutex // Keep segments of a single append contiguous across OFDs.
	shards  [64]shard
	seq     atomic.Uint64
	count   atomic.Int64
	locks   lockTable
}

func (t *OFDTable) insert(o *ofd) {
	o.id = t.seq.Add(1)
	o.refs = 1
	o.order.L = new(sync.Mutex)
	s := &t.shards[o.id%64]
	s.Lock()
	if s.items == nil {
		s.items = make(map[uint64]*ofd)
	}
	s.items[o.id] = o
	t.count.Add(1)
	s.Unlock()
}
func (t *OFDTable) ref(id, n uint64) *ofd {
	s := &t.shards[id%64]
	s.Lock()
	o := s.items[id]
	if o != nil {
		o.refs += n
	}
	s.Unlock()
	return o
}
func (t *OFDTable) drop(id, n uint64) error {
	s := &t.shards[id%64]
	s.Lock()
	o := s.items[id]
	o.refs -= n
	last := o.refs == 0
	if last {
		delete(s.items, id)
		t.count.Add(-1)
	}
	s.Unlock()
	if !last {
		return nil
	}
	t.locks.release(o.fid, id, true)
	if o.appendFile != nil {
		o.appendFile.Close()
	}
	if o.file != nil {
		return o.file.Close()
	}
	return nil
}
func (j *session) newOFD(o *ofd) { j.s.ofds.insert(o); j.omu.Lock(); j.owned[o.id] = 1; j.omu.Unlock() }
func (j *session) acquire(id uint64) (*ofd, error) {
	j.omu.Lock()
	defer j.omu.Unlock()
	if j.owned[id] == 0 {
		return nil, unix.EBADF
	}
	o := j.s.ofds.ref(id, 1)
	if j.s.ep.SlotLife[o.slot].Load() != o.life {
		j.s.ofds.drop(id, 1)
		return nil, unix.ESTALE
	}
	return o, nil
}
func (j *session) dup(id uint64) error {
	j.omu.Lock()
	defer j.omu.Unlock()
	if j.owned[id] == 0 {
		return unix.EBADF
	}
	j.s.ofds.ref(id, 1)
	j.owned[id]++
	return nil
}
func (j *session) drop(id uint64) error {
	j.omu.Lock()
	n := j.owned[id]
	if n == 0 {
		j.omu.Unlock()
		return unix.EBADF
	}
	o := j.s.ofds.ref(id, 0)
	if n == 1 {
		delete(j.owned, id)
	} else {
		j.owned[id]--
	}
	j.s.ofds.locks.release(o.fid, j.id, false)
	j.omu.Unlock()
	return j.s.ofds.drop(id, 1)
}
func (o *ofd) reserve() uint64 {
	o.order.L.Lock()
	t := o.ticket
	o.ticket++
	o.order.L.Unlock()
	return t
}
func (o *ofd) await(t uint64) {
	o.order.L.Lock()
	for o.serving != t {
		o.order.Wait()
	}
	o.order.L.Unlock()
}
func (o *ofd) complete() { o.order.L.Lock(); o.serving++; o.order.Broadcast(); o.order.L.Unlock() }

type inheritEntry struct {
	refs   map[uint64]uint64
	leases []uint64
	end    time.Time
}

func (j *session) retain(ids []byte) ([16]byte, error) {
	full := len(ids) == 0
	var token [16]byte
	rand.Read(token[:])
	j.omu.Lock()
	defer j.omu.Unlock()
	j.s.tokenMu.Lock()
	defer j.s.tokenMu.Unlock()
	if len(j.s.tokens) >= 4096 {
		return token, unix.ENOSPC
	}
	refs := make(map[uint64]uint64)
	if len(ids) == 0 {
		for id, n := range j.owned {
			refs[id] = n
		}
	} else {
		for len(ids) > 0 {
			id := le.Uint64(ids)
			ids = ids[8:]
			if j.owned[id] == 0 {
				return token, unix.EBADF
			}
			refs[id] = 1
		}
	}
	for id, n := range refs {
		j.s.ofds.ref(id, n)
	}
	var leases []uint64
	if full {
		j.s.leaseMu.Lock()
		for id := range j.mapped {
			leases = append(leases, id)
			j.s.leases[id].refs++
		}
		j.s.leaseMu.Unlock()
	}
	j.s.tokens[token] = inheritEntry{refs, leases, time.Now().Add(30 * time.Second)}
	return token, nil
}
func (s *Server) consume(j *session, token [16]byte, keep bool) error {
	s.tokenMu.Lock()
	defer s.tokenMu.Unlock()
	e, ok := s.tokens[token]
	if !ok || time.Now().After(e.end) {
		return unix.ESTALE
	}
	if !keep {
		delete(s.tokens, token)
	}
	for _, id := range e.leases {
		if j == nil {
			s.dropLease(id)
		} else {
			if keep {
				s.leaseMu.Lock()
				s.leases[id].refs++
				s.leaseMu.Unlock()
			}
			j.mapped[id] = true
		}
	}
	for id, n := range e.refs {
		if j == nil {
			s.ofds.drop(id, n)
		} else {
			if keep {
				s.ofds.ref(id, n)
			}
			j.owned[id] = n
		}
	}
	return nil
}
func (s *Server) reap(now time.Time) {
	s.tokenMu.Lock()
	defer s.tokenMu.Unlock()
	for k, e := range s.tokens {
		if now.IsZero() || !now.Before(e.end) {
			delete(s.tokens, k)
			for _, id := range e.leases {
				s.dropLease(id)
			}
			for id, n := range e.refs {
				s.ofds.drop(id, n)
			}
		}
	}
}

type heldLock struct {
	life       uint32
	generation *atomic.Uint32
	owner      uint64
	start, end uint64
	pid        int32
	kind       uint16
	flock      bool
}
type lockTable struct {
	mu      sync.Mutex
	files   map[uint64][]heldLock
	notify  chan struct{}
	waiting map[uint64]map[uint64]int
}

func (t *lockTable) signal() {
	if t.notify != nil {
		close(t.notify)
		t.notify = nil
	}
}
func (t *lockTable) release(fid, owner uint64, flock bool) {
	t.mu.Lock()
	defer t.mu.Unlock()
	items := t.files[fid]
	out := items[:0]
	for _, h := range items {
		if h.owner != owner || h.flock != flock {
			out = append(out, h)
		}
	}
	if len(out) != len(items) {
		t.save(fid, out)
		t.signal()
	}
}
func (t *lockTable) save(fid uint64, items []heldLock) {
	if len(items) == 0 {
		delete(t.files, fid)
		return
	}
	if t.files == nil {
		t.files = make(map[uint64][]heldLock)
	}
	t.files[fid] = items
}
func (t *lockTable) cycle(from, to uint64, seen map[uint64]bool) bool {
	if from == to {
		return true
	}
	if seen[from] {
		return false
	}
	seen[from] = true
	for next := range t.waiting[from] {
		if t.cycle(next, to, seen) {
			return true
		}
	}
	return false
}
func (t *lockTable) apply(ctx context.Context, fid uint64, w heldLock, cmd uint32, block bool, req *OvnfsLockReq) error {
	t.mu.Lock()
	defer t.mu.Unlock()
	// flock upgrades release the previous shared grant before sleeping;
	// otherwise two simultaneous shared-to-exclusive conversions deadlock.
	if w.flock && w.kind < 2 {
		items := t.files[fid]
		out := items[:0]
		for _, h := range items {
			if h.flock && h.owner == w.owner && h.kind != w.kind {
				continue
			}
			out = append(out, h)
		}
		if len(out) != len(items) {
			t.save(fid, out)
			t.signal()
		}
	}
	for {
		if w.generation != nil && w.generation.Load() != w.life {
			return unix.ESTALE
		}
		items := t.files[fid]
		var conflict *heldLock
		if w.kind != 2 {
			for i := range items {
				h := &items[i]
				if h.flock == w.flock && h.owner != w.owner && h.start < w.end && w.start < h.end && (w.kind == 1 || h.kind == 1) {
					conflict = h
					break
				}
			}
		}
		if cmd == 3 {
			req.Type = 2
			if conflict != nil {
				req.Type = conflict.kind
				req.PID = conflict.pid
				req.Start = conflict.start
				req.Len = 0
				if conflict.end != math.MaxUint64 {
					req.Len = conflict.end - conflict.start
				}
				req.Whence = 0
			}
			return nil
		}
		if conflict == nil {
			out := make([]heldLock, 0, len(items)+2)
			for _, h := range items {
				if w.owner != h.owner || w.flock != h.flock || h.end <= w.start || h.start >= w.end {
					out = append(out, h)
					continue
				}
				if h.start < w.start {
					left := h
					left.end = w.start
					out = append(out, left)
				}
				if h.end > w.end {
					h.start = w.end
					out = append(out, h)
				}
			}
			if w.kind != 2 {
				out = append(out, w)
			}
			t.save(fid, out)
			t.signal()
			return nil
		}
		if !block {
			return unix.EAGAIN
		}
		other := conflict.owner
		if !w.flock {
			if t.cycle(other, w.owner, make(map[uint64]bool)) {
				return unix.EDEADLK
			}
			if t.waiting == nil {
				t.waiting = make(map[uint64]map[uint64]int)
			}
			if t.waiting[w.owner] == nil {
				t.waiting[w.owner] = make(map[uint64]int)
			}
			t.waiting[w.owner][other]++
		}
		if t.notify == nil {
			t.notify = make(chan struct{})
		}
		changed := t.notify
		t.mu.Unlock()
		select {
		case <-changed:
		case <-ctx.Done():
		}
		t.mu.Lock()
		if !w.flock {
			edges := t.waiting[w.owner]
			edges[other]--
			if edges[other] == 0 {
				delete(edges, other)
			}
			if len(edges) == 0 {
				delete(t.waiting, w.owner)
			}
		}
		if err := ctx.Err(); err != nil {
			return err
		}
	}
}

func (t *lockTable) retire(slot uint16) {
	t.mu.Lock()
	defer t.mu.Unlock()
	for id := range t.files {
		if uint16(id>>41) == slot {
			delete(t.files, id)
		}
	}
	t.signal()
}

// releaseSession removes all process-scoped record locks, even if a close
// raced the completion of a blocking F_SETLKW on the last owned descriptor.
func (t *lockTable) releaseSession(session uint64) {
	t.mu.Lock()
	defer t.mu.Unlock()
	changed := false
	for fid, items := range t.files {
		out := items[:0]
		for _, h := range items {
			if h.flock || h.owner != session {
				out = append(out, h)
			}
		}
		if len(out) != len(items) {
			t.save(fid, out)
			changed = true
		}
	}
	if changed {
		t.signal()
	}
}

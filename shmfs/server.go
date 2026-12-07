//go:build darwin || linux

package shmfs

import (
	"context"
	"errors"
	"net"
	"os"
	"path"
	"path/filepath"
	"strings"
	"sync"
	"sync/atomic"
	"time"

	"github.com/stencil-hq/ovnfs/admin"
	"github.com/stencil-hq/ovnfs/checkout"
	"github.com/stencil-hq/ovnfs/export"
	"github.com/stencil-hq/ovnfs/stats"
	"golang.org/x/sys/unix"
)

// Server owns SHM sessions and the epoch page shared by every hooked client.
type Server struct {
	materialMu                       sync.Mutex
	materialCache                    map[materialKey]string
	materializing                    map[materialKey]*materialWait
	alias                            [SlotCount]atomic.Bool
	refreshMu                        sync.Mutex
	opts                             Options
	dir                              string
	routeMount                       string // physical spelling of the mount, never followed as a read donor
	dev                              uint32
	export                           *export.Export
	b                                *export.SHMBackend
	reg                              *checkout.Registry
	listener                         *net.UnixListener
	ep                               *OvnfsEpochPage
	epochMem                         []byte
	epochFile                        *os.File
	epochMu                          sync.RWMutex
	once                             sync.Once
	done                             chan struct{}
	wg                               sync.WaitGroup
	mu                               sync.Mutex
	closed                           bool
	conns                            map[*net.UnixConn]struct{}
	sessions                         map[uint64]*session
	bytes                            int64
	ids                              atomic.Uint64
	ofds                             OFDTable
	tokenMu                          sync.Mutex
	tokens                           map[[16]byte]inheritEntry
	leaseMu                          sync.Mutex
	leases                           map[uint64]*MmapLease
	nsMu                             sync.Mutex
	timers                           [0x64]*stats.Timer
	execTimer, mmapTimer             *stats.Timer
	unwatch, unbarrier, ungeneration func()
	gate                             sync.Mutex
	active, holds                    int
	resume, drained                  chan struct{}
	dirtyMu                          sync.Mutex
	dirty                            map[string]map[string]struct{}
}

// Listen prepares the protected Unix socket, cache epochs, and write barrier.
func Listen(socketPath string, e *export.Export, reg *checkout.Registry, opts Options) (*Server, error) {
	if e == nil || reg == nil || opts.StateDir == "" || !filepath.IsAbs(opts.Mount) || len(opts.Mount) >= 1024 {
		return nil, unix.EINVAL
	}
	opts.Mount = filepath.Clean(opts.Mount)
	if opts.ArenaSize == 0 {
		opts.ArenaSize = 16 << 20
	}
	if opts.ArenaSize < 1<<20 || opts.ArenaSize > 256<<20 {
		return nil, unix.EINVAL
	}
	if opts.NumIOQPs == 0 {
		opts.NumIOQPs = 4
	}
	opts.NumIOQPs = min(max(opts.NumIOQPs, 1), 16)
	s := &Server{opts: opts, dir: filepath.Join(opts.StateDir, "shm"), dev: PathBucket(opts.Mount) | 0x4f560000, reg: reg, export: e, b: e.SHM(), done: make(chan struct{}), sessions: make(map[uint64]*session), conns: make(map[*net.UnixConn]struct{}), tokens: make(map[[16]byte]inheritEntry), leases: make(map[uint64]*MmapLease)}
	if err := os.MkdirAll(s.dir, 0700); err != nil {
		return nil, err
	}
	l, err := admin.Listen(socketPath)
	if err != nil {
		return nil, err
	}
	s.listener = l.(*net.UnixListener)
	s.epochMem, s.ep, s.epochFile, err = createEpoch(s.dir)
	if err != nil {
		l.Close()
		return nil, err
	}
	// Resolve the parent, not the mounted root (the kernel frontend may not
	// be serving yet). If its spelling is unknown simply grant no routes.
	if dir, err := filepath.EvalSymlinks(filepath.Dir(opts.Mount)); err == nil {
		s.routeMount = filepath.Join(dir, filepath.Base(opts.Mount))
	}
	s.ungeneration = reg.OnGeneration(func(slot uint16) {
		// Runs under the registry/freeze locks, before reads may rebind.
		// Cancellation drains these callbacks before Close unmaps the page.
		s.ep.Invalidate(slot, "", nil, nil)
	})
	s.unwatch = e.OnMutate(func(slot uint16, p string, kind export.Mutation) {
		s.epochMu.RLock()
		defer s.epochMu.RUnlock()
		if s.ep == nil {
			return
		}
		p = strings.Trim(p, "/")
		switch kind {
		case export.MutateTree:
			s.ep.SlotTreeEpoch[slot].Add(1)
			s.ep.BumpNamespace(slot, p)
		case export.MutateEntry:
			s.ep.BumpNamespace(slot, p)
		default:
			if s.alias[slot].Load() {
				s.ep.SlotTreeEpoch[slot].Add(1)
			}
			s.ep.BumpFile(slot, p)
		}
	})
	for _, name := range reg.Names() {
		s.Changed(name, true)
	}
	s.unbarrier = s.b.SetWriteBarrier(s.Quiesce)
	for op, name := range opNames {
		if name != "" {
			s.timers[op] = opts.Stats.Timer("shm", name)
		}
	}
	s.execTimer = opts.Stats.Timer("shm", "MATERIALIZE_EXEC")
	s.mmapTimer = opts.Stats.Timer("shm", "GET_MMAP_FD")
	s.wg.Go(s.maintenance)
	return s, nil
}

// Serve accepts local same-UID clients until Close stops the listener.
func (s *Server) Serve() error {
	for {
		c, err := s.listener.AcceptUnix()
		if err != nil {
			if errors.Is(err, net.ErrClosed) {
				return nil
			}
			return err
		}
		if err = admin.CheckPeer(c); err != nil {
			c.Close()
			continue
		}
		s.mu.Lock()
		if s.closed || len(s.conns) >= 512 {
			s.mu.Unlock()
			c.Close()
			continue
		}
		s.conns[c] = struct{}{}
		s.wg.Go(func() { defer func() { c.Close(); s.mu.Lock(); delete(s.conns, c); s.mu.Unlock() }(); s.control(c) })
		s.mu.Unlock()
	}
}

// Close detaches clients and waits for every mapping user before unmapping.
func (s *Server) Close() error {
	s.once.Do(func() {
		s.mu.Lock()
		s.closed = true
		close(s.done)
		s.listener.Close()
		for c := range s.conns {
			c.Close()
		}
		s.mu.Unlock()
		s.wg.Wait()
		s.unbarrier()
		s.unwatch()
		s.ungeneration()
		s.reap(time.Time{})
		s.cleanMaterialized()
		s.epochMu.Lock()
		s.ep = nil
		unix.Munmap(s.epochMem)
		s.epochFile.Close()
		s.epochMu.Unlock()
	})
	return nil
}

// Sessions reports attached client processes.
func (s *Server) Sessions() int { s.mu.Lock(); defer s.mu.Unlock(); return len(s.sessions) }

// ActiveOFDs reports open descriptions, including outstanding inherit tokens.
func (s *Server) ActiveOFDs() int { return int(s.ofds.count.Load()) }

// Invalidate publishes path and subtree changes made directly by the daemon.
func (s *Server) Invalidate(co string, paths, trees []string) {
	slot, _, ok := s.b.SlotOf(co)
	if !ok {
		return
	}
	// Registry invalidations run outside the checkout lock. A removed entry
	// may previously have been a directory, so invalidate its descendants.
	if len(trees) == 0 {
		for _, p := range paths {
			_, e := s.b.Lstat(path.Join(co, p))
			if errors.Is(e, os.ErrNotExist) || errors.Is(e, unix.ENOTDIR) {
				trees = []string{p}
				break
			}
		}
	}
	s.epochMu.RLock()
	defer s.epochMu.RUnlock()
	if s.ep != nil {
		s.ep.Invalidate(slot, co, paths, trees)
	}
}

// Changed invalidates virtual-root listings after checkout addition or removal.
func (s *Server) Changed(co string, added bool) {
	// Retire runs under the registry lock. Never call SlotOf under epochMu;
	// retry if the registry could have retired our sample in between locks.
	for {
		s.epochMu.RLock()
		if s.ep == nil {
			s.epochMu.RUnlock()
			return
		}
		seq := s.ep.NamespaceEpoch.Load()
		s.epochMu.RUnlock()
		var slot uint16
		var life uint32
		var found bool
		if added {
			slot, life, found = s.b.SlotOf(co)
		}
		s.epochMu.Lock()
		if s.ep == nil {
			s.epochMu.Unlock()
			return
		}
		if added && s.ep.NamespaceEpoch.Load() != seq {
			s.epochMu.Unlock()
			continue
		}
		if found {
			s.ep.SetSlotLife(slot, life)
		}
		s.ep.NamespaceEpoch.Add(1)
		s.ep.BumpNamespace(0, co)
		s.epochMu.Unlock()
		return
	}
}

// Retire revokes cached metadata from an entire checkout slot.
func (s *Server) Retire(co string, slot uint16) {
	s.epochMu.Lock()
	defer s.epochMu.Unlock()
	if s.ep != nil {
		s.alias[slot].Store(false)
		s.ep.Retire(slot)
		s.ofds.locks.retire(slot)
		s.ep.BumpNamespace(0, co)
	}
}

// Quiesce pauses write admission until all previously admitted writes complete.
func (s *Server) Quiesce(ctx context.Context) (func(), error) {
	if err := s.observe(ctx); err != nil {
		return nil, err
	}
	return s.allow, nil
}

// observe takes the read-side grant without constructing a release closure on the I/O fast path.
func (s *Server) observe(ctx context.Context) error {
	s.gate.Lock()

	s.holds++
	var ch chan struct{}
	if s.active != 0 {
		if s.drained == nil {
			s.drained = make(chan struct{})
		}
		ch = s.drained
	}
	s.gate.Unlock()
	if ch != nil {
		select {
		case <-ch:
		case <-ctx.Done():
			s.allow()
			return ctx.Err()
		}
	}
	return nil
}
func (s *Server) allow() {
	s.gate.Lock()
	s.holds--
	if s.holds == 0 && s.resume != nil {
		close(s.resume)
		s.resume = nil
	}
	s.gate.Unlock()
}
func (s *Server) admit(ctx context.Context, idle bool) (func(), error) {
	outer, err := s.reg.QuiesceExcluding(ctx, "shm")
	if err != nil {
		return nil, err
	}
	for {
		s.gate.Lock()
		if s.holds == 0 && (!idle || s.active == 0) {
			s.active++
			s.gate.Unlock()
			return outer, nil
		}
		var ch chan struct{}
		if s.holds != 0 {
			if s.resume == nil {
				s.resume = make(chan struct{})
			}
			ch = s.resume
		} else {
			if s.drained == nil {
				s.drained = make(chan struct{})
			}
			ch = s.drained
		}
		s.gate.Unlock()
		select {
		case <-ch:
		case <-ctx.Done():
			outer()
			return nil, ctx.Err()
		}
	}
}
func (s *Server) mark(p string) {
	if s.opts.RefreshMount == nil {
		return
	}
	co, rel, _ := strings.Cut(p, "/")
	if co == "" {
		return
	}
	s.dirtyMu.Lock()
	if s.dirty == nil {
		s.dirty = make(map[string]map[string]struct{})
	}
	m := s.dirty[co]
	if m == nil {
		m = make(map[string]struct{})
		s.dirty[co] = m
	}
	m[rel] = struct{}{}
	s.dirtyMu.Unlock()
}
func (s *Server) refresh() {
	if s.opts.RefreshMount == nil {
		return
	}
	s.refreshMu.Lock()
	defer s.refreshMu.Unlock()
	s.dirtyMu.Lock()
	sets := s.dirty
	s.dirty = nil
	s.dirtyMu.Unlock()
	for co, m := range sets {
		p := make([]string, 0, len(m))
		for rel := range m {
			p = append(p, path.Clean(rel))
		}
		s.opts.RefreshMount(co, p)
	}
}
func (s *Server) maintenance() {
	t := time.NewTicker(time.Second)
	defer t.Stop()
	var refresh <-chan time.Time
	if s.opts.RefreshMount != nil {
		r := time.NewTicker(20 * time.Millisecond)
		defer r.Stop()
		refresh = r.C
	}
	for {
		select {
		case <-s.done:
			return
		case <-refresh:
			s.refresh()
		case now := <-t.C:
			s.reap(now)
			s.ep.DaemonAliveSeq.Add(1)
			s.mu.Lock()
			for _, j := range s.sessions {
				j.header.DaemonHeartbeatNs.Store(uint64(now.UnixNano()))
				j.checkWakeReceipt(now)
			}
			s.mu.Unlock()
		}
	}
}

// leave completes a previously admitted mutation, then drops the other frontends' cache exclusions.
func (s *Server) leave(outer func()) {
	s.gate.Lock()
	s.active--
	if s.active == 0 && s.drained != nil {
		close(s.drained)
		s.drained = nil
	}
	s.gate.Unlock()
	outer()
}

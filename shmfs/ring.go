//go:build darwin || linux

package shmfs

import (
	"net"
	"os"
	"sync"
	"sync/atomic"
	"unsafe"

	"golang.org/x/sys/unix"
)

type geometry struct {
	queues, depth, slab, arena, data, end uint32
	classes                               [4]OvnfsSlabClass
}

const (
	epochSize = uint32(unsafe.Sizeof(OvnfsEpochPage{}))
	qpCtrlOff = PageAlign + epochSize
	ringsOff  = qpCtrlOff + PageAlign
)

func align(n uint32) uint32 { return (n + PageAlign - 1) &^ (PageAlign - 1) }
func layout(n, d, arena uint32) geometry {
	g := geometry{queues: n, depth: d, slab: ringsOff + PageAlign + n*align(d*96)}
	g.arena = g.slab + PageAlign
	g.data = g.arena + PageAlign
	g.end = g.data
	for i, size := range [...]uint32{4096, 65536, 262144, 1 << 20} {
		share := uint32(4)
		if i == 0 {
			share = 2
		}
		num := arena / 14 * share / size
		g.classes[i] = OvnfsSlabClass{BaseOff: g.end, SlotSize: size, SlotCount: num}
		g.end += num * size
	}
	g.end = align(g.end)
	return g
}
func view[T any](mem []byte, off uint32) *T { return (*T)(unsafe.Add(unsafe.Pointer(&mem[0]), off)) }

// Wire buffers need not have native alignment. Never dereference a client-chosen address as a struct.
func bytesOf[T any](v *T) []byte { return unsafe.Slice((*byte)(unsafe.Pointer(v)), unsafe.Sizeof(*v)) }
func decode[T any](buf []byte) (t T, ok bool) {
	if len(buf) < int(unsafe.Sizeof(t)) {
		return t, false
	}
	copy(bytesOf(&t), buf)
	return t, true
}
func put[T any](dst []byte, v *T) error {
	if len(dst) < int(unsafe.Sizeof(*v)) {
		return unix.ERANGE
	}
	copy(dst, bytesOf(v))
	return nil
}

type queue struct {
	sess                 *session
	id, head, tail, mask uint32
	ctrl                 *OvnfsQpCtrl
	sq                   []OvnfsSqe
	cq                   []OvnfsCqe
	wake                 net.Conn
	mu                   sync.Mutex
	pending              sync.WaitGroup
	progressMu           sync.Mutex
	consumed             uint32
	writes               map[uint32]bool
	changed              chan struct{}
	capture              [8]OvnfsSqe
}

func (j *session) initRegion(pid uint32) {
	g := j.g
	h := view[OvnfsShmSuperblock](j.mem, 0)
	j.header = h
	h.Magic = ShmMagic
	h.ABIMajor = ABIMajor
	h.Features = supportedFeatures
	h.RegionSize = uint64(g.end)
	h.SessionID = j.id
	h.EpochOrigin = j.s.ep.EpochOrigin
	h.PageSize = PageAlign
	h.CachelineSize = Cacheline
	h.DaemonPID = uint32(os.Getpid())
	h.ClientPID = pid
	h.MountDevID = j.s.dev
	h.NumIOQPs = g.queues
	h.AdminSQDepth = 64
	h.AdminCQDepth = 64
	h.IOSQDepth = g.depth
	h.IOCQDepth = g.depth
	h.EpochOff = PageAlign
	h.EpochSize = epochSize
	h.QPCtrlOff = qpCtrlOff
	h.QPCtrlStride = 512
	h.RingsOff = ringsOff
	h.RingsSize = g.slab - h.RingsOff
	h.SlabOff = g.slab
	h.SlabSize = g.end - g.slab
	h.MaxIOBytes = maxIO
	h.MaxSGLSegs = maxSGL
	h.MaxInlineOpenRead = maxInlineOpenRead
	h.SpinWindowUS = 30
	h.MountPrefixLen = uint32(copy(h.MountPrefix[:], j.s.opts.Mount))
	sh := view[OvnfsSlabHeader](j.mem, g.slab)
	sh.Magic = SlabMagic
	sh.NumClasses = 4
	sh.SGLArenaOff = g.arena
	sh.SGLArenaSize = PageAlign
	sh.DataStartOff = g.data
	copy(sh.Classes[:], g.classes[:])
	off := h.RingsOff
	for i := range j.queues {
		q := &j.queues[i]
		q.sess = j
		q.id = uint32(i)
		depth := g.depth
		if i == 0 {
			depth = 64
		}
		q.mask = depth - 1
		q.ctrl = view[OvnfsQpCtrl](j.mem, h.QPCtrlOff+uint32(i)*512)
		c := q.ctrl
		c.QPID = q.id
		c.SQMask = q.mask
		c.CQMask = q.mask
		c.SQRingOff = off
		c.CQRingOff = off + depth*64
		q.sq = unsafe.Slice(view[OvnfsSqe](j.mem, off), depth)
		q.cq = unsafe.Slice(view[OvnfsCqe](j.mem, c.CQRingOff), depth)
		off += align(depth * 96)
	}
	h.DaemonState.Store(1)
}
func (j *session) buf(off, n uint32) ([]byte, error) {
	if n == 0 && off == 0 {
		return nil, nil
	}
	end := uint64(off) + uint64(n)
	if off < j.g.data || end > uint64(len(j.mem)) {
		return nil, unix.EINVAL
	}
	return j.mem[off:end:end], nil
}
func (j *session) segments(s OvnfsSqe, segs *[maxSGL]OvnfsSglDesc) (int, error) {
	if s.DataLen > maxIO {
		return 0, unix.EINVAL
	}
	if s.Flags&sqSGL == 0 {
		_, err := j.buf(s.DataOff, s.DataLen)
		segs[0] = OvnfsSglDesc{DataOff: s.DataOff, Len: s.DataLen}
		return 1, err
	}
	n := s.Aux0
	if n == 0 || n > maxSGL || s.DataOff < j.g.arena || uint64(s.DataOff)+uint64(n)*16 > uint64(j.g.data) {
		return 0, unix.EINVAL
	}
	var total uint64
	for i := range n {
		seg, _ := decode[OvnfsSglDesc](j.mem[s.DataOff+i*16:])
		if seg.Len == 0 || seg.Flags != 0 || seg.Reserved != 0 {
			return 0, unix.EINVAL
		}
		if _, err := j.buf(seg.DataOff, seg.Len); err != nil {
			return 0, err
		}
		segs[i] = seg
		total += uint64(seg.Len)
	}
	if total != uint64(s.DataLen) {
		return 0, unix.EINVAL
	}
	return int(n), nil
}
func (q *queue) publish(r OvnfsCqe) {
	q.mu.Lock()
	defer q.mu.Unlock()
	if q.tail-q.ctrl.CQHead.Load() > q.mask {
		q.fail()
		return
	}
	out := &q.cq[q.tail&q.mask]
	out.CID = r.CID
	out.Status = r.Status
	out.ResVal = r.ResVal
	out.ResLen = r.ResLen
	out.Aux = r.Aux
	out.EpochLo = r.EpochLo
	phase := 1 ^ ((q.tail / (q.mask + 1)) & 1)
	atomic.StoreUint32(&out.FlagsPhase, r.FlagsPhase|phase)
	q.tail++
	q.ctrl.CQTail.Store(q.tail)
	q.ctrl.CQCompletions.Add(1)
	q.sess.header.DaemonOpsDone.Add(1)
	if q.ctrl.CQWakeState.CompareAndSwap(WakeSleeping, WakeActive) {
		if _, err := q.wake.Write(wakeup[:]); err != nil {
			q.fail()
		}
	}
}

var wakeup = [1]byte{1}

func (q *queue) fail() {
	if q.ctrl.QPFlags.Swap(1) == 0 && q.sess.s.opts.Logf != nil {
		q.sess.s.opts.Logf("shmfs: abort session %d: queue %d protocol or wake failure", q.sess.id, q.id)
	}
	q.sess.conn.Close()
	q.sess.cancel()
}

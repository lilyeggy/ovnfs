//go:build darwin || linux

package shmfs

import (
	"errors"
	"io"
	"runtime"
	"time"

	"golang.org/x/sys/unix"
)

func (q *queue) run() {
	defer q.pending.Wait()
	var bell [64]byte
	for q.sess.ctx.Err() == nil {
		if q.drain() {
			continue
		}
		until := time.Now().Add(50 * time.Microsecond)
		for q.ctrl.SQTail.Load() == q.head && time.Now().Before(until) {
			runtime.Gosched()
		}
		if q.ctrl.SQTail.Load() != q.head {
			continue
		}
		q.ctrl.SQWakeState.Store(WakeSleeping)
		if q.ctrl.SQTail.Load() == q.head {
			if _, err := q.wake.Read(bell[:]); err != nil {
				switch {
				case q.sess.ctx.Err() != nil:
				case errors.Is(err, io.EOF), errors.Is(err, unix.ECONNRESET):
					// The client exited and the kernel closed its end: the
					// session ends, nothing was violated.
					q.sess.conn.Close()
					q.sess.cancel()
				default:
					q.fail()
				}
				return
			}
		}
		q.ctrl.SQWakeState.Store(WakeActive)
	}
}
func (q *queue) drain() bool {
	tail := q.ctrl.SQTail.Load()
	count := tail - q.head
	if count > q.mask+1 {
		q.fail()
		return false
	}
	if count == 0 {
		return false
	}
	q.sess.releaseWakeFiles()
	for i := uint32(0); i < count && i < 64; {
		start := q.head
		n := uint32(0)
		barrier := false
		for {
			sq := q.sq[(start+n)&q.mask]
			if n < 8 {
				q.capture[n] = sq
			}
			barrier = barrier || sq.Flags&sqDrain != 0
			n++
			if sq.Flags&sqLink == 0 || start+n == tail {
				break
			}
		}
		if n > 8 || q.capture[n-1].Flags&sqLink != 0 {
			for x := range n {
				sq := q.sq[(start+x)&q.mask]
				q.publish(OvnfsCqe{CID: sq.CID, Status: 22})
				q.finish(start + x)
			}
			q.accept(start+n, nil)
			i += n
			continue
		}
		if barrier {
			q.pending.Wait()
		}
		sq := q.capture[0]
		var serial *ofd
		var ticket uint64
		var release func()
		var err error
		if n == 1 && sq.Opcode == opWrite {
			serial, err = q.sess.acquire(sq.OFDID)
			if err == nil {
				ticket = serial.reserve()
				if sq.Flags&sqAsync != 0 {
					release, err = q.sess.s.admit(q.sess.ctx, false)
					if err == nil {
						// Other processes drop what they cached of the file as soon
						// as the writer's call returned; the write itself reports
						// the file's current name once applied.
						q.sess.s.ep.BumpFile(serial.slot, serial.path)
					}
				}
			}
		}
		q.accept(start+n, q.capture[:n])
		i += n
		if err != nil {
			if serial != nil {
				serial.await(ticket)
				serial.complete()
				q.sess.s.ofds.drop(serial.id, 1)
			}
			q.publish(OvnfsCqe{CID: sq.CID, Status: errno(err)})
			q.finish(start)
			continue
		}
		heavy := n == 1 && (sq.Opcode == opLock || sq.Flags&sqAsync != 0 || count > 1 && (sq.Opcode == opOpen || sq.Opcode == opReaddir || sq.Opcode == opFsync || sq.DataLen > 65536))
		if !barrier && heavy && q.dispatch(workItem{q, sq, start, serial, ticket, release}) {
			continue
		}
		if n == 1 {
			q.single(sq, start, serial, ticket, release)
		} else {
			q.chain(q.capture[:n], start)
		}
	}
	return true
}
func (q *queue) single(s OvnfsSqe, seq uint32, o *ofd, ticket uint64, release func()) {
	if o != nil {
		o.await(ticket)
	}
	r := q.execute(s, o)
	if o != nil {
		o.complete()
		q.sess.s.ofds.drop(o.id, 1)
	}
	if release != nil {
		q.sess.s.leave(release)
	}
	q.publish(r)
	q.finish(seq)
}
func (q *queue) chain(sq []OvnfsSqe, start uint32) {
	var last uint64
	failed := false
	for i, s := range sq {
		if s.Flags&sqPrevOFD != 0 {
			s.OFDID = last
		}
		var r OvnfsCqe
		if failed && !(s.Opcode == opClose && s.Flags&sqRunOnErr != 0 && last != 0) {
			r = OvnfsCqe{CID: s.CID, Status: 125, FlagsPhase: cqCanceled}
		} else {
			r = q.execute(s, nil)
			if r.Status != 0 {
				failed = true
			} else if s.Opcode == opOpen || s.Opcode == opDup || s.Opcode == opAdopt {
				last = r.ResVal
			}
		}
		q.publish(r)
		q.finish(start + uint32(i))
	}
}
func (q *queue) execute(s OvnfsSqe, o *ofd) OvnfsCqe {
	r := OvnfsCqe{CID: s.CID}
	if int(s.Opcode) >= len(opNames) || opNames[s.Opcode] == "" {
		r.Status = 38
		return r
	}
	if s.Opcode <= opCancel && q.id != 0 {
		r.Status = 22
		return r
	}
	timer := q.sess.s.timers[s.Opcode]
	t := timer.Start()
	q.ctrl.SQInflight.Add(1)
	// An acknowledged async write has passed admission but need not yet have
	// reached the backing. Do not fetch/cache a pre-write result in that gap.
	switch s.Opcode {
	case opOpen, opStat, opBatchStat, opRead, opReadlink, opReaddir, opAccess, opRealpath, opSeek, opGetxattr, opListxattr:
		err := q.sess.s.observe(q.sess.ctx)
		if err != nil {
			r.Status = errno(err)
		} else {
			r.Status = errno(q.op(s, &r, o))
			q.sess.s.allow()
		}
	default:
		r.Status = errno(q.op(s, &r, o))
	}
	q.ctrl.SQInflight.Add(^uint32(0))
	timer.Since(t)
	if s.Opcode == opClose || s.Opcode == opFsync || s.Opcode == opFlush {
		q.sess.s.refresh()
	}
	return r
}

// accept records outstanding mutations before releasing the corresponding SQ
// slots. A flush can wait for prior writes without waiting on a blocked lock.
func (q *queue) accept(head uint32, batch []OvnfsSqe) {
	q.progressMu.Lock()
	for i, s := range batch {
		mut := false
		switch s.Opcode {
		case opWrite, opTruncate, opSetattr, opMkdir, opUnlink, opRmdir, opRename, opLink, opSymlink, opMknod, opCopyRange, opSetxattr, opRemovexattr:
			mut = true
		case opOpen:
			mut = s.Aux0&(oCreate|oTrunc) != 0
		}
		if mut {
			if q.writes == nil {
				q.writes = make(map[uint32]bool)
			}
			q.writes[q.head+uint32(i)] = true
		}
	}
	q.head = head
	q.consumed = head
	q.ctrl.SQHead.Store(head)
	q.signalProgress()
	q.progressMu.Unlock()
}
func (q *queue) signalProgress() {
	if q.changed != nil {
		close(q.changed)
		q.changed = nil
	}
}
func (q *queue) finish(seq uint32) {
	q.progressMu.Lock()
	if q.writes[seq] {
		delete(q.writes, seq)
		q.signalProgress()
	}
	q.progressMu.Unlock()
}
func (j *session) flush() error {
	for i := 1; i < len(j.queues); i++ {
		q := &j.queues[i]
		until := q.ctrl.SQTail.Load()
		q.progressMu.Lock()
		for {
			pending := int32(until-q.consumed) > 0
			if pending && until-q.consumed > q.mask+1 {
				q.progressMu.Unlock()
				return unix.EINVAL
			}
			if !pending {
				for seq := range q.writes {
					if int32(until-seq) > 0 {
						pending = true
						break
					}
				}
			}
			if !pending {
				break
			}
			if q.changed == nil {
				q.changed = make(chan struct{})
			}
			ch := q.changed
			q.progressMu.Unlock()
			select {
			case <-ch:
			case <-j.ctx.Done():
				return j.ctx.Err()
			}
			q.progressMu.Lock()
		}
		q.progressMu.Unlock()
	}
	return nil
}

// workItem contains only daemon-owned request fields; slab pages remain pinned by the session.
type workItem struct {
	q       *queue
	sqe     OvnfsSqe
	seq     uint32
	ofd     *ofd
	ticket  uint64
	release func()
}

func (w workItem) run() {
	defer w.q.pending.Done()
	w.q.single(w.sqe, w.seq, w.ofd, w.ticket, w.release)
}
func (q *queue) dispatch(w workItem) bool {
	j := q.sess
	q.pending.Add(1)
	select {
	case j.pool <- w:
		return true
	default:
	}
	for n := j.poolSize.Load(); n < j.poolLimit; n = j.poolSize.Load() {
		if j.poolSize.CompareAndSwap(n, n+1) {
			j.workers.Go(func() {
				w.run()
				for {
					select {
					case next := <-j.pool:
						next.run()
					case <-j.ctx.Done():
						return
					}
				}
			})
			return true
		}
	}
	q.pending.Done()
	return false
}

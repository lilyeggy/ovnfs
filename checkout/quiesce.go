package checkout

import (
	"context"
	"slices"
	"sync"
	"sync/atomic"
	"time"
)

// quiesceLimit bounds how long Quiesce waits for write caches to drain.
const quiesceLimit = 5 * time.Second

// Quiesce drains client write caches before a direct filesystem operation. Its
// release must be held through that operation, even after ctx expires. The
// export's counted grant gate permits concurrent and nested acquisitions; this
// wrapper must never serialize them or acquire registry/freeze locks, because
// the client's WRITE and FLUSH requests still need Enter while draining.
//
// Acquisition is bounded to five seconds or the caller's earlier deadline.
// The bound arms a timer only once the gate waits on its context: a file
// server calls this for every request, and when nothing is cached the gate
// returns without looking, which then costs no timer (arming one wakes the
// runtime's network poller, several microseconds on a request). A nil
// Config.Quiesce is safe only for exports that never grant write caching.
func (r *Registry) Quiesce(ctx context.Context) (func(), error) {
	return r.QuiesceExcluding(ctx, "")
}

// QuiesceExcluding drains client caches and every write barrier but owner's
// before that owner admits work into its own queue.
func (r *Registry) QuiesceExcluding(ctx context.Context, owner string) (func(), error) {
	if err := checkContext(ctx); err != nil {
		return nil, err
	}
	barriers := r.writeBarriers.Load()
	if r.config.Quiesce == nil && barriers == nil {
		return func() {}, nil
	}
	wait := newBounded(ctx, quiesceLimit)
	defer wait.cancel()
	release, err := acquireBarriers(wait, r.config.Quiesce, barriers, owner)
	if err == nil {
		err = wait.expired()
	}
	if err != nil {
		if release != nil {
			release()
		}
		return nil, coded(err)
	}
	if release == nil {
		return func() {}, nil
	}
	return release, nil
}

type writeBarrier func(context.Context) (func(), error)

type writeBarrierEntry struct {
	owner string
	fn    *writeBarrier
}

// acquireBarriers accumulates releases in reverse acquisition order. A failed
// gate can itself return a partial hold, which is unwound before earlier gates.
func acquireBarriers(ctx context.Context, first writeBarrier, barriers *[]writeBarrierEntry, exclude string) (func(), error) {
	var release func()
	acquire := func(fn writeBarrier) error {
		resume, err := fn(ctx)
		if resume != nil {
			if prior := release; prior != nil {
				release = func() { resume(); prior() }
			} else {
				release = resume
			}
		} else if err == nil {
			return failure("io", "write-cache quiesce returned no release")
		}
		return err
	}
	if first != nil {
		if err := acquire(first); err != nil {
			return release, err
		}
	}
	if barriers != nil {
		for _, b := range *barriers {
			if exclude != "" && b.owner == exclude {
				continue
			}
			if err := acquire(*b.fn); err != nil {
				return release, err
			}
		}
	}
	return release, nil
}

// AddWriteBarrier replaces owner's write-cache gate. Its cancellation removes
// only this registration, never a later server using the same owner.
func (r *Registry) AddWriteBarrier(owner string, fn func(context.Context) (func(), error)) (cancel func()) {
	gate := writeBarrier(fn)
	update := func(remove bool) {
		for {
			old := r.writeBarriers.Load()
			var entries []writeBarrierEntry
			if old != nil {
				entries = *old
			}
			i := slices.IndexFunc(entries, func(b writeBarrierEntry) bool { return b.owner == owner })
			if remove && (i < 0 || entries[i].fn != &gate) {
				return
			}
			next := slices.Clone(entries)
			switch {
			case remove || fn == nil:
				if i < 0 {
					return
				}
				next = slices.Delete(next, i, i+1)
			case i >= 0:
				next[i].fn = &gate
			default:
				next = append(next, writeBarrierEntry{owner: owner, fn: &gate})
			}
			var ptr *[]writeBarrierEntry
			if len(next) != 0 {
				ptr = &next
			}
			if r.writeBarriers.CompareAndSwap(old, ptr) {
				return
			}
		}
	}
	update(false)
	return func() { update(true) }
}

// SetWriteBarrier registers the file server's daemon-side write cache with
// direct checkout operations and filesystem calls made by other frontends.
func (r *Registry) SetWriteBarrier(fn func(context.Context) (func(), error)) {
	r.AddWriteBarrier("nfs", fn)
}

// bounded is context.WithTimeout(parent, limit) whose timer, and the
// derived context holding it, exist only once Done or Err is called.
// Deadline answers without them, so a callee may still bound its own waits.
type bounded struct {
	parent   context.Context
	deadline time.Time
	mu       sync.Mutex // serializes arming
	armed    atomic.Pointer[armedContext]
	canceled atomic.Bool
}

// armedContext is the derived context once armed and its cancel.
type armedContext struct {
	ctx  context.Context
	stop context.CancelFunc
}

// newBounded returns parent bounded to limit from now or parent's earlier deadline.
func newBounded(parent context.Context, limit time.Duration) *bounded {
	deadline := time.Now().Add(limit)
	if d, ok := parent.Deadline(); ok && d.Before(deadline) {
		deadline = d
	}
	return &bounded{parent: parent, deadline: deadline}
}

// Deadline reports the bound without arming it.
func (b *bounded) Deadline() (time.Time, bool) { return b.deadline, true }

// Done arms the bound and returns its channel.
func (b *bounded) Done() <-chan struct{} { return b.arm().Done() }

// Err arms the bound and reports why it is done.
func (b *bounded) Err() error { return b.arm().Err() }

// Value forwards to the parent.
func (b *bounded) Value(key any) any { return b.parent.Value(key) }

// arm returns the derived context, creating it on first use. One armed
// after cancel is canceled at once, as WithTimeout's would be by then.
func (b *bounded) arm() context.Context {
	if a := b.armed.Load(); a != nil {
		return a.ctx
	}
	b.mu.Lock()
	a := b.armed.Load()
	if a == nil {
		ctx, stop := context.WithDeadline(b.parent, b.deadline)
		a = &armedContext{ctx: ctx, stop: stop}
		b.armed.Store(a)
	}
	b.mu.Unlock()
	// Either cancel sees the stored context or this sees canceled.
	if b.canceled.Load() {
		a.stop()
	}
	return a.ctx
}

// cancel releases the timer, if armed, once the gate returned.
func (b *bounded) cancel() {
	b.canceled.Store(true)
	if a := b.armed.Load(); a != nil {
		a.stop()
	}
}

// expired reports what the derived context's Err would after the gate
// returned: the parent's error, or DeadlineExceeded past the bound. It arms
// nothing that was not armed.
func (b *bounded) expired() error {
	if a := b.armed.Load(); a != nil {
		return a.ctx.Err()
	}
	if err := b.parent.Err(); err != nil {
		return err
	}
	if !time.Now().Before(b.deadline) {
		return context.DeadlineExceeded
	}
	return nil
}

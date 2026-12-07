//go:build darwin || linux

package shmfs

import (
	"math"
	"math/bits"
	"sync/atomic"
)

// A change marks two bits in one atomic word, chosen independently of the
// path's primary epoch bucket. At 24 of 32 bits set the block starts a new
// generation: an old reader can no longer use that block to prove absence.
// This bounds storage and insertion work regardless of checkout lifetime.
func changeBits(h uint64) (word, mask uint32) {
	h = (h ^ h>>33) * 0xff51afd7ed558ccd
	h = (h ^ h>>33) * 0xc4ceb9fe1a85ec53
	h ^= h >> 33
	a := uint32(h>>12) & 31
	b := (a + 1 + uint32((h>>17)%31)) & 31
	return uint32(h) & 4095, 1<<a | 1<<b
}

func markChanged(word *atomic.Uint64, mask uint32) {
	for old := word.Load(); ; old = word.Load() {
		gen, set := uint32(old>>32), uint32(old)
		if set&mask == mask {
			return
		}
		set |= mask
		if bits.OnesCount32(set) >= 24 && gen < math.MaxUint32 {
			gen++
			set = mask
		}
		if word.CompareAndSwap(old, uint64(gen)<<32|uint64(set)) {
			return
		}
	}
}

// notePath publishes the Bloom evidence before changing the path counter.
// Observing a new counter cannot race ahead of this insertion.
func (e *OvnfsEpochPage) notePath(p string) {
	h := pathHash(p)
	w, mask := changeBits(h)
	markChanged(&e.ChangedWords[w], mask)
	e.BucketEpoch[bucketOf(h)].Add(1)
}

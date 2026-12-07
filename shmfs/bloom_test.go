//go:build darwin || linux

package shmfs

import (
	"fmt"
	"math"
	"math/bits"
	"strconv"
	"sync"
	"sync/atomic"
	"testing"
)

func TestRouteChangeFilter(t *testing.T) {
	const original, collision = "lane/route-seed", "lane/bump-48975"
	var e OvnfsEpochPage
	i, mask := changeBits(pathHash(original))
	if PathBucket(original) != PathBucket(collision) || bits.OnesCount32(mask) != 2 {
		t.Fatal("invalid collision fixture")
	}
	e.notePath(collision)
	if e.BucketEpoch[PathBucket(original)].Load() != 1 || uint32(e.ChangedWords[i].Load())&mask == mask {
		t.Fatal("bucket collision looked like a change to the original path")
	}
	e.notePath(original)
	if uint32(e.ChangedWords[i].Load())&mask != mask {
		t.Fatal("a real change was not recorded")
	}

	var word atomic.Uint64
	var wg sync.WaitGroup
	for i := range 12 {
		wg.Go(func() { markChanged(&word, 1<<i|1<<15) })
	}
	wg.Wait()
	if got := word.Load(); got != (1<<12)-1|1<<15 {
		t.Fatalf("lost concurrent insertions: %x", got)
	}
	word.Store((1 << 23) - 1)
	markChanged(&word, 3<<23)
	if got := word.Load(); got != uint64(1)<<32|3<<23 {
		t.Fatalf("cleared old bits without retiring the generation: %x", got)
	}
	word.Store(uint64(math.MaxUint32)<<32 | 0x7fffffff)
	markChanged(&word, 3<<30)
	if got := word.Load(); got != math.MaxUint64 {
		t.Fatalf("reused an old generation: %x", got)
	}
}

// BenchmarkRouteChangeFilter compares false conflicts for equal 32 KiB indexes
// over an insertion-only window. Maybe/expired results mean "cannot prove
// unchanged", not an incorrect grant. The timed loop is insertion, not I/O.
func BenchmarkRouteChangeFilter(b *testing.B) {
	const words = 4096
	for _, n := range []int{1024, 8192, 32768} {
		b.Run(fmt.Sprintf("%d_changes", n), func(b *testing.B) {
			hashes := make([]uint64, n)
			for i := range hashes {
				hashes[i] = pathHash("co/changed/" + strconv.Itoa(i))
			}
			var counters [words]uint64
			var filter [words]atomic.Uint64
			for b.Loop() {
				for i := range filter {
					filter[i].Store(0)
					counters[i] = 0
				}
				for _, h := range hashes {
					w, mask := changeBits(h)
					markChanged(&filter[w], mask)
					counters[bucketOf(h)%words]++
				}
			}
			const queries = 65536
			var bucketMaybe, bloomMaybe int
			for i := range queries {
				h := pathHash("co/unchanged/" + strconv.Itoa(i))
				w, mask := changeBits(h)
				v := filter[w].Load()
				if counters[bucketOf(h)%words] != 0 {
					bucketMaybe++
				}
				if v>>32 != 0 || uint32(v)&mask == mask {
					bloomMaybe++
				}
			}
			b.ReportMetric(100*float64(bucketMaybe)/queries, "bucket-maybe-%")
			b.ReportMetric(100*float64(bloomMaybe)/queries, "bloom-maybe-%")
		})
	}
}

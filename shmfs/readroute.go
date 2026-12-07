//go:build darwin || linux

package shmfs

import (
	"encoding/binary"
	"path/filepath"
	"strings"

	"github.com/stencil-hq/ovnfs/export"
)

// Bit 1 distinguishes immutable from guarded publications of otherwise
// identical rows. ABI 3 readers already treat an even ticket as opaque. An
// immutable ticket only grants direct reads together with the OPEN CQE flag.
const routeImmutableBit = 2

func routeIndex(fid uint64) uint64 { return (fid * 0x9e3779b97f4a7c15) >> 54 }

// routeWord packs at most eight path bytes, padding only the last word.
func routeWord(p string) uint64 {
	if len(p) >= 8 {
		return binary.LittleEndian.Uint64([]byte(p[:8]))
	}
	var word uint64
	for i := range len(p) {
		word |= uint64(p[i]) << (8 * i)
	}
	return word
}

func (r *OvnfsReadRoute) matches(a OvnfsAttr, d export.ReadDonor) bool {
	if r.Fid.Load() != a.Ino || r.Epoch.Load() != a.SlotAnyEpoch || r.Dev.Load() != d.Dev || r.Ino.Load() != d.Ino || r.Size.Load() != d.Size || r.MtimeNs.Load() != uint64(d.MtimeNs) || r.PathLen.Load() != uint64(len(d.Path)) {
		return false
	}
	for i := 0; i < len(d.Path); i += 8 {
		if r.PathWords[i/8].Load() != routeWord(d.Path[i:]) {
			return false
		}
	}
	return true
}

// publishRoute returns an even, nonzero OFD-specific ticket, or zero to keep
// using SHM. Contention is a miss. Never reset a row sequence, even on wrap.
func (e *OvnfsEpochPage) publishRoute(a OvnfsAttr, d export.ReadDonor) uint64 {
	if d.FID == 0 || d.FID != a.Ino || d.Slot == 0 || uint32(d.Slot) != a.CheckoutSlot || d.Life == 0 || d.Life != a.CheckoutLife || d.Size != a.Size || len(d.Path) > 960 || !filepath.IsAbs(d.Path) || strings.IndexByte(d.Path, 0) >= 0 {
		return 0
	}
	valid := func() bool {
		return e.SlotLife[d.Slot].Load() == a.CheckoutLife && e.SlotAnyEpoch[d.Slot].Load() == a.SlotAnyEpoch
	}
	if !valid() {
		return 0
	}
	r := &e.Routes[routeIndex(a.Ino)]
	seq := r.Seq.Load()
	if seq&1 != 0 {
		return 0
	}
	if seq != 0 && (seq&routeImmutableBit != 0) == d.Immutable && r.matches(a, d) {
		if r.Seq.Load() == seq && valid() {
			return seq
		}
		return 0
	}
	next := seq + 2
	if (next&routeImmutableBit != 0) != d.Immutable {
		next += 2
	}
	if next <= seq || !r.Seq.CompareAndSwap(seq, seq+1) {
		return 0
	}
	r.Fid.Store(a.Ino)
	r.Epoch.Store(a.SlotAnyEpoch)
	r.Dev.Store(d.Dev)
	r.Ino.Store(d.Ino)
	r.Size.Store(d.Size)
	r.MtimeNs.Store(uint64(d.MtimeNs))
	previous := int(r.PathLen.Swap(uint64(len(d.Path))))
	for i := 0; i < len(d.Path); i += 8 {
		r.PathWords[i/8].Store(routeWord(d.Path[i:]))
	}
	for i := (len(d.Path) + 7) / 8; i < (previous+7)/8; i++ {
		r.PathWords[i].Store(0)
	}
	r.Seq.Store(next)
	if !valid() {
		return 0
	}
	return next
}

// outsideMount takes a kernel-derived absolute donor name. Compare both
// spellings: /tmp and /private/tmp may designate the same mount on Darwin.
func (s *Server) outsideMount(p string) bool {
	inside := func(m string) bool {
		rest, prefix := strings.CutPrefix(p, m)
		return m == "/" || prefix && (rest == "" || rest[0] == '/')
	}
	return p != "" && s.routeMount != "" && !inside(s.opts.Mount) && !inside(s.routeMount)
}

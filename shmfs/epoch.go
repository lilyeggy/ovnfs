//go:build darwin || linux

package shmfs

import (
	"crypto/rand"
	"encoding/binary"
	"os"
	"path"
	"strings"
	"unsafe"
)

func createEpoch(dir string) ([]byte, *OvnfsEpochPage, *os.File, error) {
	mem, file, err := backing(dir, int(epochSize), true)
	if err != nil {
		return nil, nil, nil, err
	}
	e := (*OvnfsEpochPage)(unsafe.Pointer(&mem[0]))
	var seed [8]byte
	rand.Read(seed[:])
	e.EpochOrigin = binary.LittleEndian.Uint64(seed[:])
	e.Magic = EpochMagic
	e.Version = uint32(ABIMajor)
	e.SlotCount = SlotCount
	e.BucketCount = BucketCount
	e.BucketMask = BucketMask
	e.SlotLife[0].Store(1)
	return mem, e, file, nil
}
func parent(p string) string {
	if i := strings.LastIndexByte(p, '/'); i >= 0 {
		return p[:i]
	}
	return ""
}

// BumpFile publishes a completed file content or attribute mutation.
func (e *OvnfsEpochPage) BumpFile(slot uint16, p string) {
	e.notePath(p)
	e.SlotAnyEpoch[slot].Add(1)
	e.GlobalEpoch.Add(1)
}

// BumpNamespace also invalidates the target's parent listing and negative dentries.
func (e *OvnfsEpochPage) BumpNamespace(slot uint16, p string) {
	e.notePath(parent(p))
	e.BumpFile(slot, p)
}

// BumpRename invalidates both names, parents, and descendants of a moved directory.
func (e *OvnfsEpochPage) BumpRename(slot uint16, src, dst string, dir bool) {
	if dir {
		e.SlotTreeEpoch[slot].Add(1)
	}
	e.notePath(src)
	e.notePath(parent(src))
	e.BumpNamespace(slot, dst)
}

// SetSlotLife installs a new incarnation before the checkout is served.
func (e *OvnfsEpochPage) SetSlotLife(slot uint16, life uint32) {
	if e.SlotLife[slot].Swap(life) != life {
		e.SlotTreeEpoch[slot].Add(1)
		e.SlotAnyEpoch[slot].Add(1)
		e.NamespaceEpoch.Add(1)
		e.GlobalEpoch.Add(1)
	}
}

// Retire invalidates all cached names from a previous checkout incarnation.
func (e *OvnfsEpochPage) Retire(slot uint16) { e.SetSlotLife(slot, 0) }

// Invalidate publishes changes made outside an export frontend.
func (e *OvnfsEpochPage) Invalidate(slot uint16, co string, paths, trees []string) {
	if len(trees) > 0 || len(paths) == 0 {
		e.SlotTreeEpoch[slot].Add(1)
	}
	for _, p := range paths {
		p = path.Join(co, p)
		e.notePath(p)
		e.notePath(parent(p))
	}
	e.SlotAnyEpoch[slot].Add(1)
	e.GlobalEpoch.Add(1)
}
func (e *OvnfsEpochPage) snapshot(slot uint16, p string) OvnfsAttr {
	return OvnfsAttr{CheckoutSlot: uint32(slot), CheckoutLife: e.SlotLife[slot].Load(), SlotAnyEpoch: e.SlotAnyEpoch[slot].Load(), SlotTreeEpoch: e.SlotTreeEpoch[slot].Load(), BucketEpoch: e.BucketEpoch[PathBucket(p)].Load()}
}

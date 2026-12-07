//go:build darwin || linux

package export

import (
	"os"
	"path"
	"syscall"

	"github.com/go-git/go-billy/v5"
	"github.com/stencil-hq/ovnfs/checkout"
	"github.com/stencil-hq/ovnfs/overlay"
)

// ReadDonor is a positive byte-source attestation, not authority to reopen the
// checkout path. Immutable grants admit reads on a pinned inode; other grants
// require staging and a post-read stat and generation check. An empty Path
// grants nothing.
type ReadDonor struct {
	Path                string
	FID, Dev, Ino, Size uint64
	MtimeNs             int64
	Slot                uint16
	Life                uint32
	Immutable           bool
}

// ReadRoute inspects an already-open reader without copying up, spilling or
// relocating it. Opening and inspecting enter the ordinary write-cache gates.
// A pending NFS/SMB write affects an upper, not the retained lower. Captured
// host sources remain guarded. A freeze that rebinds an OFD revokes its epoch.
func (b *SHMBackend) ReadRoute(f billy.File) (d ReadDonor) {
	rf, ok := f.(*routerFile)
	if !ok || rf.router != b.rt || rf.flags&routerWriteFlags != 0 || rf.identity == 0 || overlay.AppleDouble(path.Base(rf.name)) {
		return d
	}
	var s checkout.Session
	if ready, _ := rf.tryShared("readroute", &s); !ready {
		return d // do not reopen by name if the original generation changed
	}
	defer rf.mu.RUnlock()
	defer s.Done()
	slot, life := s.Slot()
	overlay.InspectReadDonor(rf.file, func(host *os.File, expected os.FileInfo) func() {
		info := expected
		if info == nil {
			var err error
			if info, err = host.Stat(); err != nil {
				return nil
			}
		}
		st, ok := info.Sys().(*syscall.Stat_t)
		if !ok || !info.Mode().IsRegular() {
			return nil
		}
		name, err := HostFilePath(host)
		if err != nil || overlay.AppleDouble(path.Base(name)) {
			return nil
		}
		// nil expected is explicit overlay provenance, never inferred from
		// mode or host path. Frozen locals are independent clones/copies.
		// Freeze closes upper handles and detaches writable mappings onto the
		// new upper before publishing raw layers. Don't extend that proof to
		// an inode with another host link, even when both names look private.
		d = ReadDonor{Path: name, FID: fileID(slot, rf.identity), Slot: slot, Life: life, Dev: uint64(st.Dev), Ino: uint64(st.Ino), Size: uint64(info.Size()), MtimeNs: info.ModTime().UnixNano(), Immutable: expected == nil && st.Nlink == 1}
		if expected != nil {
			// Once *this* source handle has switched to the store it never
			// follows a later restoration of the host's old size and mtime.
			rt, name := b.rt, rf.name
			return func() { rt.notifyMutate(slot, name, MutateTree) }
		}
		return nil
	})
	return d
}

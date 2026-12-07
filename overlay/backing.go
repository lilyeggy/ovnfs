package overlay

import (
	"errors"
	"os"
	"path"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"syscall"

	"github.com/go-git/go-billy/v5"
	"github.com/stencil-hq/ovnfs/internal/clone"
	"github.com/stencil-hq/ovnfs/internal/hostfile"
	"github.com/stencil-hq/ovnfs/internal/ident"
)

// ErrNeedMaterialize means a reader's bytes cannot safely be handed out as a host inode.
var ErrNeedMaterialize = errors.New("overlay: backing requires materialization")

type hostBacking struct {
	file  *os.File
	host  string
	rel   string
	upper bool
	mode  os.FileMode
}

// SpillAndOpenHost opens a regular file for mapping, copying up only for writable access.
func (f *FS) SpillAndOpenHost(p string, writable bool) (file *os.File, hostPath string, isUpper bool, err error) {
	flag := os.O_RDONLY
	if writable {
		flag = os.O_RDWR
	}
	b, err := f.openBacking(p, 0, flag, false)
	return b.file, b.host, b.upper, err
}

// OpenMappedFile returns the inode and resolved upper-relative name for an open
// handle, never substituting a new occupant of a renamed or unlinked file's path.
func (f *FS) OpenMappedFile(name string, opened billy.File, flag int) (file *os.File, rel string, upper bool, err error) {
	if flag != os.O_RDONLY && flag != os.O_WRONLY && flag != os.O_RDWR {
		return nil, "", false, syscall.EINVAL
	}
	i, ok := opened.(ident.Identifier)
	if !ok || i.Identity() == 0 {
		return nil, "", false, ErrNeedMaterialize
	}
	id := i.Identity()
	b, err := f.openBacking(name, id, flag, false)
	if errors.Is(err, syscall.ESTALE) || missing(err) {
		if at, ok := f.Locate(id); ok {
			b, err = f.openBacking(at, id, flag, false)
		} else if flag == os.O_RDONLY {
			err = ErrNeedMaterialize // the retained reader still has the unlinked bytes
		}
	}
	return b.file, b.rel, b.upper, err
}

// HostExecPath resolves an executable, returning isHost false for content requiring materialization.
func (f *FS) HostExecPath(p string) (hostPath string, isHost bool, mode os.FileMode, err error) {
	b, err := f.openBacking(p, 0, os.O_RDONLY, true)
	if errors.Is(err, ErrNeedMaterialize) {
		return "", false, b.mode, nil
	}
	return b.host, err == nil, b.mode, err
}

// openBacking resolves every component in the merged view: a lower symlink's
// target may be hidden or replaced in the upper. Never follow a host mount path.
func (f *FS) openBacking(name string, expected ident.ID, flag int, exec bool) (b hostBacking, err error) {
	p := Clean(name)
	f.await(p)
	f.staging.RLock()
	defer f.staging.RUnlock()
	f.lockSync(p)
	defer f.mu.Unlock()
	if err := f.loadIndex(); err != nil {
		return b, err
	}
retry:
	p, s, info, err := f.resolveBacking(name, true)
	if err != nil {
		return b, err
	}
	if expected != 0 && handleID(info) != expected {
		return b, syscall.ESTALE
	}
	b.mode, b.rel = info.Mode(), p
	if info.IsDir() {
		return b, syscall.EISDIR
	}
	if !b.mode.IsRegular() || exec && b.mode.Perm()&0o111 == 0 {
		return b, syscall.EACCES
	}
	if flag != os.O_RDONLY {
		if err := f.mutable("mmap", p); err != nil {
			return b, err
		}
		if !s.upper {
			if err := ownerAccess(b.mode, p, flag); err != nil {
				return b, err
			}
			if s.layer == nil {
				changed, err := f.copyUpBottomForOpen(p, s.path, info, false)
				if err != nil {
					return b, err
				}
				if changed {
					goto retry
				}
			} else {
				if err := f.ensureDir(parent(p)); err != nil {
					return b, err
				}
				if err := f.copyUpDisk(p, s, info); err != nil {
					return b, err
				}
			}
			s.upper = true
		}
	}
	open := func(host string) error {
		if !exec {
			b.file, err = hostfile.OpenFile(host, flag, 0)
			if err != nil {
				return err
			}
		}
		b.host = host
		return nil
	}
	switch {
	case s.upper:
		if m := f.files[p]; m != nil {
			if m.path == "" {
				return b, ErrNeedMaterialize
			}
			if err := f.spillAs(m, p); err != nil {
				return b, err
			}
		}
		err = open(f.up(p))
		if err == nil && flag != os.O_RDONLY {
			// Publish the pin while this is still the resolved inode, before
			// returning a descriptor that can outlive every daemon handle.
			if err = f.pinMapped(p); err != nil {
				err = errors.Join(err, b.file.Close())
				b.file, b.host = nil, ""
			}
		}
		b.upper = err == nil
	case s.layer != nil:
		err = s.layer.Content(s.path, func(host, blob string) error {
			if blob != "" {
				return ErrNeedMaterialize
			}
			return open(host)
		})
	default:
		bottom := f.bottom
		f.mu.Unlock()
		fd, openErr := bottomHost(bottom, s.path)
		f.mu.Lock()
		if openErr != nil {
			return b, openErr
		}
		b.host = fd.Name()
		if exec {
			// A loose content object can be regular and readable yet lack
			// the virtual entry's executable bits. Do not chmod a donor.
			actual, statErr := fd.Stat()
			err = errors.Join(statErr, fd.Close())
			if err == nil && (actual.Mode().Perm()&0o111 == 0 || !filepath.IsAbs(b.host)) {
				b.host = ""
				err = ErrNeedMaterialize
			}
		} else {
			b.file = fd
		}
	}
	return b, err
}

// resolveBacking follows merged pathname components under f.mu, never handing
// an unresolved symlink to host operations. Absolute targets start at the overlay root.
func (f *FS) resolveBacking(name string, follow bool) (string, source, os.FileInfo, error) {
	p := Clean(name)
	for links := 0; ; {
		if err := f.idleOps(p); err != nil {
			return "", source{}, nil, err
		}
		end := 0
		for {
			next := strings.IndexByte(p[end:], '/')
			if next < 0 {
				end = len(p)
			} else {
				end += next
			}
			q := p[:end]
			s, info, err := f.lookup(q)
			if err != nil {
				return "", source{}, nil, err
			}
			if info.Mode()&os.ModeSymlink != 0 && (follow || next >= 0) {
				if links == 40 {
					return "", source{}, nil, &os.PathError{Op: "backing", Path: name, Err: syscall.ELOOP}
				}
				target, err := f.readlink(s, q)
				if err != nil {
					return "", source{}, nil, err
				}
				if !filepath.IsAbs(target) {
					target = path.Join(parent(q), target)
				}
				p = Clean(path.Join(target, p[end:]))
				links++
				break
			}
			if next < 0 {
				return p, s, info, nil
			}
			if !info.IsDir() {
				return "", source{}, nil, &os.PathError{Op: "backing", Path: q, Err: syscall.ENOTDIR}
			}
			end++
		}
	}
}

// bottomHost never peels guarded readers: their validation must run after
// every read, something a raw mapping cannot do. A mixed bottom can decline
// even a bare host descriptor if it represents an LFS/store object.
func bottomHost(bottom Bottom, p string) (*os.File, error) {
	if b, ok := bottom.(interface {
		OpenHost(string) (*os.File, error)
	}); ok {
		return b.OpenHost(p)
	}
	c, err := bottom.Open(p)
	if err != nil {
		return nil, err
	}
	if fd, ok := c.(*os.File); ok {
		return fd, nil
	}
	return nil, errors.Join(ErrNeedMaterialize, c.Close())
}

// MappedPinsDir is private to one checkout upper. A hard link per handed-out
// inode prevents inode-number reuse, survives rename and does not depend on
// mutable attributes (a native copyfile can replace even the identity xattr).
// Closing a lease cannot revoke a dup or mapping, so only an inode with no
// names left in this upper can be forgotten.
const MappedPinsDir = metaPrefix + "mmap"

// mappedPins names private links by their actual inode. Readers of host
// metadata subtract that link from the virtual link count. The pointer in
// idStore stays nil for an ordinary upper or immutable layer.
type mappedPins struct {
	mu    sync.RWMutex
	names map[inodeKey]string
}

// loadMappedPins reconstitutes pins from the links themselves (not their
// filenames). On open, discard links left alone by a completed unlink.
func (s *idStore) loadMappedPins(root string, writable bool) error {
	dir := filepath.Join(root, MappedPinsDir)
	entries, err := os.ReadDir(dir)
	if errors.Is(err, os.ErrNotExist) {
		return nil
	}
	if err != nil {
		return err
	}
	var pins *mappedPins
	for _, entry := range entries {
		info, err := entry.Info()
		if err != nil {
			return err
		}
		p := filepath.Join(dir, entry.Name())
		if !info.Mode().IsRegular() {
			return &os.PathError{Op: "load mapping", Path: p, Err: syscall.EINVAL}
		}
		if queueHost && hardLinks(info) == 1 && writable {
			if err := os.Remove(p); err != nil {
				return err
			}
			continue
		}
		key, err := inodeOf(p, info)
		if err != nil {
			return err
		}
		if pins == nil {
			pins = &mappedPins{names: make(map[inodeKey]string)}
		}
		pins.names[key] = entry.Name()
	}
	if pins == nil && writable {
		return os.Remove(dir)
	}
	s.pins.Store(pins)
	return nil
}

func (pins *mappedPins) has(key inodeKey) bool {
	pins.mu.RLock()
	_, ok := pins.names[key]
	pins.mu.RUnlock()
	return ok
}

// visibleLinks removes the private hard link from an otherwise native stat.
func (s *idStore) visibleLinks(info os.FileInfo, key inodeKey) os.FileInfo {
	if s != nil {
		if pins := s.pins.Load(); pins != nil && pins.has(key) {
			if adjusted, ok := relinked(info, -1); ok {
				return adjusted
			}
		}
	}
	return info
}

// pinMapped runs under f.mu, after spill/copy-up. No power-loss barrier is
// necessary: a daemon crash preserves directory entries and native mappings
// alike, and a kernel restart cannot preserve the mapping.
func (f *FS) pinMapped(p string) error {
	key, ok := f.pathIDs[p]
	if !ok {
		return &os.PathError{Op: "pin mapping", Path: p, Err: syscall.ESTALE}
	}
	pins := f.ids.pins.Load()
	if pins != nil && pins.has(key) {
		return nil
	}
	dir := f.up(MappedPinsDir)
	if pins == nil {
		if err := f.preserveDirTime("", func() error {
			if err := os.Mkdir(dir, 0o700); !errors.Is(err, os.ErrExist) {
				return err
			}
			return nil
		}); err != nil {
			return err
		}
		pins = &mappedPins{names: make(map[inodeKey]string)}
	}
	name := strconv.FormatUint(key.inode, 16)
	if err := os.Link(f.up(p), filepath.Join(dir, name)); err != nil {
		return err
	}
	pins.mu.Lock()
	pins.names[key] = name
	pins.mu.Unlock()
	f.ids.pins.Store(pins)
	return nil
}

// pruneMappedPins reclaims unlinked files, including large ones in an
// otherwise empty checkout. Flush calls it after applying all queued changes:
// dropping a pin before a deferred unlink would lose protection on a crash.
func (f *FS) pruneMappedPins() error {
	if f.ids == nil {
		return nil
	}
	pins := f.ids.pins.Load()
	if pins == nil {
		return nil
	}
	dir := f.up(MappedPinsDir)
	pins.mu.Lock()
	defer pins.mu.Unlock()
	for key, pin := range pins.names {
		if f.index != nil {
			if f.aliases[key].first != "" {
				continue
			}
		} else {
			// A cold upper has no alias index. Do not warm it to prune.
			if !queueHost {
				continue
			}
			info, err := os.Lstat(filepath.Join(dir, pin))
			if err != nil {
				return err
			}
			if hardLinks(info) != 1 {
				continue
			}
		}
		if err := os.Remove(filepath.Join(dir, pin)); err != nil {
			return err
		}
		delete(pins.names, key)
	}
	if len(pins.names) != 0 {
		return nil
	}
	f.ids.pins.Store(nil)
	if f.index != nil {
		return f.preserveDirTime("", func() error { return os.Remove(dir) })
	}
	return os.Remove(dir)
}

// moveMappedPins keeps the pins with the live inodes, never the frozen copies. A
// single rename is replayable in either direction, including for pins whose
// only names are inside the separately moved jj workspace.
func moveMappedPins(from, to string) error {
	src := filepath.Join(from, MappedPinsDir)
	if _, err := os.Lstat(src); errors.Is(err, os.ErrNotExist) {
		return nil
	} else if err != nil {
		return err
	}
	if err := os.MkdirAll(to, 0o755); err != nil {
		return err
	}
	return os.Rename(src, filepath.Join(to, MappedPinsDir))
}

// mappedStage names the staged snapshot of the i-th mapped name in a freeze intent.
func mappedStage(root string, i int) string {
	return filepath.Join(root, workName, "snap-mmap-"+strconv.Itoa(i))
}

// StageMappedFiles clones each pinned upper inode once, staging its hard-link
// names outside the optional private workspace. The caller has flushed the
// upper and excludes filesystem calls. Without a pin directory it doesn't
// even load the upper index.
func (f *FS) StageMappedFiles(workspace string) (paths []string, err error) {
	f.mu.Lock()
	defer f.mu.Unlock()
	if f.ids == nil {
		return nil, nil
	}
	pins := f.ids.pins.Load()
	if pins == nil {
		return nil, nil
	}
	if err := f.loadIndex(); err != nil {
		return nil, err
	}
	defer func() {
		if err != nil {
			for i := range paths {
				f.ids.discard(mappedStage(f.upper, i))
			}
		}
	}()
	for key := range pins.names {
		names := f.aliases[key]
		if names.first == "" {
			continue
		}
		start := len(paths)
		add := func(p string) {
			if workspace == "" || p != workspace && !strings.HasPrefix(p, workspace+"/") {
				paths = append(paths, p)
			}
		}
		add(names.first)
		for p := range names.others {
			add(p)
		}
		if len(paths) == start {
			continue
		}
		stage := mappedStage(f.upper, start)
		if err := clone.Tree(f.up(paths[start]), stage); err != nil {
			return paths, err
		}
		if err := f.ids.persist(stage, handleID(f.index.entries[names.first].Info)); err != nil {
			return paths, err
		}
		for i := start + 1; i < len(paths); i++ {
			if err := os.Link(stage, mappedStage(f.upper, i)); err != nil {
				return paths, err
			}
		}
	}
	return paths, nil
}

// DiscardMappedFiles removes unpublished staging files while this upper is still in place.
func (f *FS) DiscardMappedFiles(paths []string) {
	f.mu.Lock()
	defer f.mu.Unlock()
	for i := range paths {
		f.ids.discard(mappedStage(f.upper, i))
	}
}

// InstallMappedFiles keeps each live mapped inode in the new upper and atomically
// replaces its layer name with the staged copy. It can replay a freeze intent
// after any individual link or rename; the layer never loses a visible name.
func InstallMappedFiles(layer, upper string, paths []string) error {
	if len(paths) == 0 {
		return moveMappedPins(layer, upper)
	}
	if err := os.MkdirAll(upper, 0o755); err != nil {
		return err
	}
	frozen, err := layerStore(layer)
	if err != nil {
		return err
	}
	live, err := newUpperStore(upper, nil)
	if err != nil {
		return err
	}
	dirs := make(map[string]os.FileInfo)
	var parentDirs func(string) error
	parentDirs = func(p string) error {
		if dirs[p] != nil {
			return nil
		}
		if p != "" {
			if err := parentDirs(parent(p)); err != nil {
				return err
			}
		}
		info, err := statHost(filepath.Join(layer, p), frozen)
		if err != nil {
			return err
		}
		dir := filepath.Join(upper, p)
		if err := os.MkdirAll(dir, info.Mode().Perm()|0o700); err != nil {
			return err
		}
		if err := live.persist(dir, handleID(info)); err != nil {
			return err
		}
		dirs[p] = info
		return nil
	}
	for i, p := range paths {
		if !filepath.IsLocal(filepath.FromSlash(p)) || p != Clean(p) || reserved(p) {
			return &os.PathError{Op: "install mapping", Path: p, Err: syscall.EINVAL}
		}
		if err := parentDirs(parent(p)); err != nil {
			return err
		}
		at, dst, stage := filepath.Join(layer, p), filepath.Join(upper, p), mappedStage(layer, i)
		if _, err := os.Lstat(stage); errors.Is(err, os.ErrNotExist) {
			// Its staged copy was consumed, so the live link must be present.
			if _, err := os.Lstat(dst); err != nil {
				return err
			}
			continue
		} else if err != nil {
			return err
		}
		info, err := statHost(at, frozen)
		if err != nil {
			return err
		}
		if err := os.Link(at, dst); err != nil {
			if !errors.Is(err, os.ErrExist) {
				return err
			}
			a, aerr := os.Stat(at)
			d, derr := os.Stat(dst)
			if aerr != nil || derr != nil || !os.SameFile(a, d) {
				return err
			}
		}
		if err := live.persist(dst, handleID(info)); err != nil {
			return err
		}
		if err := os.Rename(stage, at); err != nil {
			return err
		}
	}
	if err := moveMappedPins(layer, upper); err != nil {
		return err
	}
	for p, info := range dirs {
		dst := filepath.Join(upper, p)
		if err := os.Chmod(dst, info.Mode()); err != nil {
			return err
		}
		if err := os.Chtimes(dst, info.ModTime(), info.ModTime()); err != nil {
			return err
		}
		if err := os.Chtimes(filepath.Join(layer, p), info.ModTime(), info.ModTime()); err != nil {
			return err
		}
	}
	return nil
}

// RestoreMappedFiles rolls an interrupted install back. A missing live link
// means its swap had not started. A same-inode rename before replacing the
// frozen name is a harmless no-op. Restore the pins before discarding upper.
func RestoreMappedFiles(layer, upper string, paths []string) error {
	for _, p := range paths {
		if !filepath.IsLocal(filepath.FromSlash(p)) || p != Clean(p) || reserved(p) {
			return &os.PathError{Op: "restore mapping", Path: p, Err: syscall.EINVAL}
		}
		src := filepath.Join(upper, p)
		if err := os.Rename(src, filepath.Join(layer, p)); err != nil {
			if _, statErr := os.Lstat(src); errors.Is(statErr, os.ErrNotExist) {
				continue
			}
			return err
		}
	}
	return moveMappedPins(upper, layer)
}

// RestatMappedLayer replaces cached live-inode stats with the installed snapshots'
// stats before Freeze transfers the upper index into the layer.
func (f *FS) RestatMappedLayer(layer string, paths []string) error {
	if len(paths) == 0 {
		return nil
	}
	f.mu.Lock()
	defer f.mu.Unlock()
	if f.index == nil {
		// Freeze indexes a cold upper at its new location.
		return nil
	}
	for _, p := range paths {
		info, err := statHost(filepath.Join(layer, p), f.ids)
		if err != nil {
			return err
		}
		f.setInfo(p, info)
	}
	return nil
}

// RefreshUpperStat republishes the metadata of an externally written upper inode and its aliases.
func (f *FS) RefreshUpperStat(p string) error {
	p = Clean(p)
	f.await(p)
	err := f.lockPaths(p)
	defer f.mu.Unlock()
	if err != nil {
		return err
	}
	if err := f.mutable("msync", p); err != nil {
		return err
	}
	if e, ok := f.index.entries[p]; !ok || e.Kind != KindFile || f.files[p] != nil {
		return notExist("msync", p)
	}
	return f.restat(p)
}

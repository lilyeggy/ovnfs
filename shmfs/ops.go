//go:build darwin || linux

package shmfs

import (
	"bytes"
	"context"
	"encoding/binary"
	"errors"
	"io"
	"math"
	"os"
	"path"
	"sort"
	"strings"
	"time"

	"github.com/go-git/go-billy/v5"
	"golang.org/x/sys/unix"
)

var opNames = [...]string{opNop: "NOP", opPing: "PING", opFlush: "FLUSH_BARRIER", opStats: "SESSION_STATS", opCancel: "CANCEL_CID", opOpen: "OPEN", opDup: "DUP_OFD", opClose: "CLOSE_OFD", opAdopt: "ADOPT_OFD", opLock: "LOCK", opRead: "READ", opWrite: "WRITE", opFsync: "FSYNC", opTruncate: "TRUNCATE", opSeek: "LSEEK", opStat: "STAT", opBatchStat: "BATCH_STAT", opSetattr: "SETATTR", opAccess: "ACCESS", opReadlink: "READLINK", opStatfs: "STATFS", opRealpath: "REALPATH", opMkdir: "MKDIR", opUnlink: "UNLINK", opRmdir: "RMDIR", opRename: "RENAME", opLink: "LINK", opSymlink: "SYMLINK", opMknod: "MKNOD", opCopyRange: "COPY_RANGE", opReaddir: "READDIR_BULK", opGetxattr: "GETXATTR", opSetxattr: "SETXATTR", opListxattr: "LISTXATTR", opRemovexattr: "REMOVEXATTR"}

func (j *session) current(o *ofd) (string, error) {
	if j.s.ep.SlotLife[o.slot].Load() != o.life {
		return "", unix.ESTALE
	}
	p, _, err := j.s.b.Describe(o.fid)
	return p, err
}
func (j *session) address(id, fid uint64, p string) (string, error) {
	if len(p) > 4095 {
		return "", unix.ENAMETOOLONG
	}
	for part := range strings.SplitSeq(p, "/") {
		if len(part) > 255 {
			return "", unix.ENAMETOOLONG
		}
	}
	if strings.IndexByte(p, 0) >= 0 || strings.HasPrefix(p, "/") {
		return "", unix.EINVAL
	}
	if id != 0 {
		o, err := j.acquire(id)
		if err != nil {
			return "", err
		}
		defer j.s.ofds.drop(id, 1)
		base, err := j.current(o)
		if err != nil {
			return "", err
		}
		if p != "" && !o.mode.IsDir() {
			return "", unix.ENOTDIR
		}
		p = path.Join(base, p)
	} else if fid != 0 && p == "" {
		var ok bool
		p, ok = j.s.b.Path(fid)
		if !ok {
			return "", unix.ESTALE
		}
	}
	return strings.TrimPrefix(path.Clean("/"+p), "/"), nil
}
func (j *session) snapshot(p string) OvnfsAttr {
	co, _, _ := strings.Cut(p, "/")
	slot, _, _ := j.s.b.SlotOf(co)
	return j.s.ep.snapshot(slot, p)
}
func wireMode(m os.FileMode) uint32 {
	t := uint32(unix.S_IFREG)
	switch {
	case m.IsDir():
		t = unix.S_IFDIR
	case m&os.ModeSymlink != 0:
		t = unix.S_IFLNK
	case m&os.ModeNamedPipe != 0:
		t = unix.S_IFIFO
	case m&os.ModeSocket != 0:
		t = unix.S_IFSOCK
	case m&os.ModeDevice != 0:
		if m&os.ModeCharDevice != 0 {
			t = unix.S_IFCHR
		} else {
			t = unix.S_IFBLK
		}
	}
	if m&os.ModeSetuid != 0 {
		t |= 04000
	}
	if m&os.ModeSetgid != 0 {
		t |= 02000
	}
	if m&os.ModeSticky != 0 {
		t |= 01000
	}
	return t | uint32(m.Perm())
}
func goMode(m uint32) os.FileMode {
	out := os.FileMode(m & 0777)
	if m&04000 != 0 {
		out |= os.ModeSetuid
	}
	if m&02000 != 0 {
		out |= os.ModeSetgid
	}
	if m&01000 != 0 {
		out |= os.ModeSticky
	}
	switch m & unix.S_IFMT {
	case unix.S_IFIFO:
		out |= os.ModeNamedPipe
	case unix.S_IFSOCK:
		out |= os.ModeSocket
	}
	return out
}
func (j *session) fillAttr(a OvnfsAttr, id uint64, info os.FileInfo) OvnfsAttr {
	a.Ino = id
	a.Mode = wireMode(info.Mode())
	a.Size = uint64(info.Size())
	a.Blocks = (a.Size + 511) / 512
	a.MtimeNs = info.ModTime().UnixNano()
	a.AtimeNs = a.MtimeNs
	a.CtimeNs = a.MtimeNs
	a.Blksize = 4096
	a.Nlink = 1
	a.UID = uint32(os.Geteuid())
	a.GID = uint32(os.Getegid())
	nativeAttr(&a, info.Sys())
	// The mutation callback receives a path, not all names of an inode. Once
	// clients see a multiply-linked regular file, a slot-tree bump on writes
	// prevents a cached alias from validating against an untouched bucket.
	if a.Nlink > 1 && info.Mode().IsRegular() && !j.s.alias[a.CheckoutSlot].Load() && !j.s.alias[a.CheckoutSlot].Swap(true) {
		j.s.ep.SlotTreeEpoch[a.CheckoutSlot].Add(1)
		j.s.ep.SlotAnyEpoch[a.CheckoutSlot].Add(1)
	}
	return a
}
func (j *session) attr(name string, o *ofd, follow bool) (OvnfsAttr, error) {
	if o != nil {
		a := j.s.ep.snapshot(o.slot, name)
		if a.CheckoutLife != o.life {
			return a, unix.ESTALE
		}
		if f, ok := o.file.(interface{ Stat() (os.FileInfo, error) }); ok {
			info, err := f.Stat()
			if err != nil {
				return a, err
			}
			return j.fillAttr(a, o.fid, info), nil
		}
		_, info, err := j.s.b.Describe(o.fid)
		if err != nil {
			return a, err
		}
		return j.fillAttr(a, o.fid, info), nil
	}
	a := j.snapshot(name)
	info, id, slot, life, err := j.s.b.Lookup(name, false)
	if err == nil && follow && info.Mode()&os.ModeSymlink != 0 {
		resolved, e := j.realpath(name)
		if e != nil {
			return a, e
		}
		return j.attr(resolved, nil, false)
	}
	if err != nil {
		return a, err
	}
	if uint32(slot) != a.CheckoutSlot || (slot != 0 && life != a.CheckoutLife) {
		return a, unix.ESTALE
	}
	return j.fillAttr(a, id, info), nil
}
func regular(a OvnfsAttr) bool { return a.Mode&unix.S_IFMT == unix.S_IFREG }
func hostFlags(f uint32) int {
	n := int(f & oAccess)
	for _, v := range [...]struct {
		w uint32
		h int
	}{{oCreate, os.O_CREATE}, {oExcl, os.O_EXCL}, {oTrunc, os.O_TRUNC}, {oAppend, os.O_APPEND}, {oSync, os.O_SYNC}, {oDsync, os.O_SYNC}, {oNonblock, unix.O_NONBLOCK}} {
		if f&v.w != 0 {
			n |= v.h
		}
	}
	return n
}
func (j *session) open(s OvnfsSqe, r *OvnfsCqe, p, wirePath string, data, meta []byte) error {
	f := s.Aux0
	if f&oAccess == 3 || f&^uint32(0x1fff) != 0 {
		return unix.EINVAL
	}
	inline := s.Flags&sqInline != 0
	want := s.Flags&(sqWantAttr|sqInline) != 0 || s.MetaLen >= 128
	if inline && len(data) < 128 || want && len(meta) < 128 {
		return unix.ERANGE
	}
	var file billy.File
	var info os.FileInfo
	var err error
	snap := j.snapshot(p)
	// A lower directory need not have an OS descriptor: its OFD follows the
	// stable export ID. Probe only when flags require it, or a regular open
	// reports a directory or link; common regular opens do just one open.
	probe := f&(oDirectory|oSymlink|oPath) != 0
	for attempts := 0; ; attempts++ {
		if attempts >= 4 {
			return unix.EAGAIN
		}
		if probe {
			info, _, _, _, err = j.s.b.Lookup(p, false)
			if err != nil && !(errors.Is(err, os.ErrNotExist) && f&oCreate != 0 && f&oDirectory == 0) {
				return err
			}
			if info != nil {
				if f&(oCreate|oExcl) == oCreate|oExcl {
					return unix.EEXIST
				}
				if info.Mode()&os.ModeSymlink != 0 {
					if f&oSymlink != 0 || f&(oPath|oNofollow) == oPath|oNofollow {
						break
					}
					if f&oNofollow != 0 {
						return unix.ELOOP
					}
					p, err = j.resolve(p, f&oCreate != 0)
					if err != nil {
						return err
					}
					snap = j.snapshot(p)
					continue
				}
				if f&oDirectory != 0 && !info.IsDir() {
					return unix.ENOTDIR
				}
				if info.IsDir() {
					if f&oAccess != 0 || f&(oCreate|oTrunc) != 0 {
						return unix.EISDIR
					}
					break
				}
			}
		}
		flags := hostFlags(f) | unix.O_NOFOLLOW | unix.O_NONBLOCK
		if f&oPath != 0 {
			flags = unix.O_RDONLY | unix.O_NOFOLLOW | unix.O_NONBLOCK
		}
		file, err = j.s.b.OpenFile(p, flags, goMode(s.Aux1))
		if err != nil {
			if f&oPath != 0 && info != nil && errors.Is(err, os.ErrPermission) {
				break
			}
			if errors.Is(err, unix.EISDIR) || errors.Is(err, unix.ELOOP) && f&oNofollow == 0 {
				probe = true
				continue
			}
			return err
		}
		if sf, ok := file.(interface{ Stat() (os.FileInfo, error) }); ok {
			info, err = sf.Stat()
		} else {
			info, err = j.s.b.Lstat(p)
		}
		if err != nil {
			file.Close()
			return err
		}
		break
	}
	if info == nil {
		return unix.ENOENT
	}
	if info.IsDir() && file != nil {
		err = file.Close()
		if err != nil {
			return err
		}
		file = nil
		if f&oAccess != 0 || f&(oCreate|oTrunc) != 0 {
			return unix.EISDIR
		}
	}
	fid := j.s.b.IDOf(p, info)
	if fid == 0 {
		if file != nil {
			file.Close()
		}
		return unix.ESTALE
	}
	a := j.fillAttr(snap, fid, info)
	o := &ofd{fid: fid, slot: uint16(a.CheckoutSlot), life: a.CheckoutLife, path: p, mode: info.Mode(), openFlags: f, file: file}
	o.flags.Store(f)
	o.size.Store(a.Size)
	o.sizeEpoch.Store(a.SlotAnyEpoch)
	if want {
		put(meta, &a)
		r.FlagsPhase |= cqAttr
	}
	if inline && file != nil && f&oPath == 0 && regular(a) && f&oAccess == 0 && a.Size <= uint64(min(s.Aux3, maxInlineOpenRead, uint32(len(data)-128))) {
		n, e := file.ReadAt(data[128:128+a.Size], 0)
		if e != nil && !errors.Is(e, io.EOF) {
			file.Close()
			return e
		}
		put(data, &a)
		r.ResLen = uint32(n)
		r.FlagsPhase |= cqInline | cqAttr | cqEOF
	}
	j.newOFD(o)
	r.ResVal = o.id
	r.Aux = a.CheckoutSlot
	r.EpochLo = uint32(a.SlotAnyEpoch)
	// The client's filter is keyed by the exact wire pathname. An address
	// relative to an OFD/FID, a normalized spelling or an internally followed
	// symlink cannot carry that proof, even when the data donor is valid.
	if p == wirePath && s.OFDID == 0 && s.NodeID == 0 && s.Flags&sqWantAttr != 0 && r.FlagsPhase&cqInline == 0 && regular(a) && f&(oAccess|oPath|oSymlink|oDirectory|oCreate|oExcl|oTrunc|oAppend) == 0 {
		d := j.s.b.ReadRoute(file)
		if j.s.outsideMount(d.Path) {
			if seq := j.s.ep.publishRoute(a, d); seq != 0 {
				r.FlagsPhase |= cqReadRoute
				if d.Immutable {
					r.FlagsPhase |= cqImmutable
				}
				r.Aux, r.EpochLo = uint32(seq>>32), uint32(seq)
			}
		}
	}
	if f&(oCreate|oTrunc) != 0 {
		j.s.mark(p)
	}
	return nil
}
func (j *session) rw(s OvnfsSqe, r *OvnfsCqe, o *ofd) error {
	var segs [maxSGL]OvnfsSglDesc
	n, err := j.segments(s, &segs)
	if err != nil {
		return err
	}
	f := o.flags.Load()
	write := s.Opcode == opWrite
	if f&oPath == 0 && o.mode.IsDir() {
		return unix.EISDIR
	}
	if f&oPath != 0 || o.file == nil || write && f&oAccess == oRDOnly || !write && f&oAccess == oWROnly {
		return unix.EBADF
	}
	cur := s.Flags&sqCurOff != 0 || s.Offset == math.MaxUint64
	appendMode := write && (s.Flags&sqAppend != 0 || cur && f&oAppend != 0)
	if appendMode {
		a := &j.s.ofds.appends[o.fid%64]
		a.Lock()
		defer a.Unlock()
	}
	if write || cur {
		o.ioMu.Lock()
		defer o.ioMu.Unlock()
	} else {
		o.ioMu.RLock()
		defer o.ioMu.RUnlock()
	}
	pos := int64(s.Offset)
	if cur {
		pos = o.offset
	}
	if !appendMode && (pos < 0 || int64(s.DataLen) > math.MaxInt64-pos) {
		return unix.EINVAL
	}
	file := o.file
	if appendMode {
		if o.initialAppend() {
			file = o.file
		} else {
			if o.appendFile == nil {
				var e error
				o.appendFile, _, _, e = j.s.b.OpenID(o.fid, os.O_WRONLY|os.O_APPEND|unix.O_NOFOLLOW)
				if e != nil {
					return e
				}
			}
			file = o.appendFile
		}
	} else if write && o.initialAppend() {
		if o.appendFile == nil {
			var e error
			o.appendFile, _, _, e = j.s.b.OpenID(o.fid, os.O_WRONLY|unix.O_NOFOLLOW)
			if e != nil {
				return e
			}
		}
		file = o.appendFile
	}
	for i := range n {
		seg := segs[i]
		buf := j.mem[seg.DataOff : uint64(seg.DataOff)+uint64(seg.Len)]
		var cnt int
		if !write {
			cnt, err = file.ReadAt(buf, pos)
		} else if appendMode {
			cnt, err = file.Write(buf)
		} else if w, ok := file.(io.WriterAt); ok {
			cnt, err = w.WriteAt(buf, pos)
		} else {
			return unix.ENOTSUP
		}
		r.ResLen += uint32(cnt)
		pos += int64(cnt)
		if !write && (err == io.EOF || cnt < len(buf) && err == nil) {
			r.FlagsPhase |= cqEOF
			err = nil
			break
		}
		if err != nil || cnt < len(buf) {
			if err == nil {
				err = io.ErrShortWrite
			}
			break
		}
	}
	if r.ResLen != 0 {
		if cur {
			if appendMode {
				var e error
				pos, e = file.Seek(0, io.SeekCurrent)
				if e != nil {
					return e
				}
			}
			o.offset = pos
		}
		if write {
			j.s.mark(o.path)
		}
		if !write || s.Flags&sqAsync == 0 {
			err = nil
		}
	}
	if !write && r.ResLen != 0 && r.FlagsPhase&cqEOF == 0 && j.atEOF(o, uint64(pos)) {
		r.FlagsPhase |= cqEOF
	}
	if cur {
		r.ResVal = uint64(o.offset)
	}
	if err == nil && s.Flags&sqWantAttr != 0 {
		meta, e := j.buf(s.MetaOff, s.MetaLen)
		if e != nil {
			return e
		}
		return j.attrReply(o.path, o, true, r, meta)
	}
	return err
}

// A full ReadAt can end exactly at EOF with a nil error. Reuse the opening
// size (or a refreshed one) only within the epoch in which it was sampled.
func (j *session) atEOF(o *ofd, end uint64) bool {
	ep := &j.s.ep.SlotAnyEpoch[o.slot]
	epoch := ep.Load()
	if o.sizeEpoch.Load() == epoch {
		return end >= o.size.Load()
	}
	o.sizeMu.Lock()
	defer o.sizeMu.Unlock()
	epoch = ep.Load()
	if o.sizeEpoch.Load() != epoch {
		f, ok := o.file.(interface{ Stat() (os.FileInfo, error) })
		if !ok {
			return false
		}
		i, e := f.Stat()
		if e != nil {
			return false
		}
		o.size.Store(uint64(i.Size()))
		o.sizeEpoch.Store(epoch)
	}
	return end >= o.size.Load()
}
func (o *ofd) initialAppend() bool { return o.openFlags&oAppend != 0 }
func (j *session) attrReply(p string, o *ofd, follow bool, r *OvnfsCqe, meta []byte) error {
	a, err := j.attr(p, o, follow)
	if err != nil {
		return err
	}
	if err = put(meta, &a); err != nil {
		return err
	}
	r.FlagsPhase |= cqAttr
	r.EpochLo = uint32(a.SlotAnyEpoch)
	return nil
}
func (q *queue) op(s OvnfsSqe, r *OvnfsCqe, pinned *ofd) error {
	j := q.sess
	if s.Flags&sqSGL != 0 && s.Opcode != opRead && s.Opcode != opWrite {
		return unix.EINVAL
	}
	if s.Opcode == opRead || s.Opcode == opWrite {
		o := pinned
		if o == nil {
			var err error
			o, err = j.acquire(s.OFDID)
			if err != nil {
				return err
			}
			defer j.s.ofds.drop(o.id, 1)
		}
		return j.rw(s, r, o)
	}
	data, err := j.buf(s.DataOff, s.DataLen)
	if err != nil {
		return err
	}
	meta, err := j.buf(s.MetaOff, s.MetaLen)
	if err != nil {
		return err
	}
	if s.MetaOff == 0 && s.Flags&(sqInplace|sqInline|sqWantAttr) != 0 {
		meta = data
	}
	switch s.Opcode {
	case opNop:
		return nil
	case opPing:
		r.ResVal = j.s.ep.GlobalEpoch.Load()
		return nil
	case opFlush:
		if s.Aux0 > 1 || s.Aux0 == 1 && s.Aux1 >= SlotCount {
			return unix.EINVAL
		}
		if err := j.flush(); err != nil {
			return err
		}
		if s.Aux0 == 1 {
			if err := j.s.observe(j.ctx); err != nil {
				return err
			}
			j.s.allow()
		}
		return nil
	case opStats:
		if len(data) < 24 {
			return unix.ERANGE
		}
		j.omu.Lock()
		count := len(j.owned)
		j.omu.Unlock()
		le.PutUint64(data, j.header.DaemonOpsDone.Load())
		le.PutUint64(data[8:], j.header.ClientOpsSub.Load())
		le.PutUint64(data[16:], uint64(count))
		r.ResLen = 24
		return nil
	case opCancel:
		k := uint64(s.Aux0)<<32 | uint64(s.Aux1)
		j.cMu.Lock()
		cancel := j.blocked[k]
		if cancel != nil {
			cancel()
		}
		j.cMu.Unlock()
		if cancel == nil {
			return unix.ENOENT
		}
		return nil
	case opDup:
		r.ResVal = s.OFDID
		return j.dup(s.OFDID)
	case opClose:
		if s.Aux0&1 != 0 {
			o, e := j.acquire(s.OFDID)
			if e != nil {
				return e
			}
			e = j.s.b.SyncFile(o.path, o.fid, o.file)
			j.s.ofds.drop(o.id, 1)
			cerr := j.drop(s.OFDID)
			if e != nil {
				return e
			}
			return cerr
		}
		return j.drop(s.OFDID)
	case opBatchStat:
		return j.batchStat(s, r, data, meta)
	case opCopyRange:
		return j.copyRange(s, r, data)
	}
	var o *ofd
	if s.OFDID != 0 {
		o, err = j.acquire(s.OFDID)
		if err != nil {
			return err
		}
		defer j.s.ofds.drop(o.id, 1)
	}
	switch s.Opcode {
	case opSeek, opLock, opFsync, opReaddir, opAdopt:
		if o == nil {
			return unix.EBADF
		}
		switch s.Opcode {
		case opSeek:
			return j.seek(s, r, o)
		case opLock:
			return q.lock(s, o, data)
		case opFsync:
			if o.flags.Load()&oPath != 0 || o.file == nil && !o.mode.IsDir() {
				return unix.EBADF
			}
			o.ioMu.Lock()
			defer o.ioMu.Unlock()
			return j.s.b.SyncFile(o.path, o.fid, o.file)
		case opReaddir:
			return j.readDir(s, r, o, data)
		case opAdopt:
			if s.Aux0 == 2 {
				o.ioMu.Lock()
				o.flags.Store(o.flags.Load()&^(oAppend|oNonblock) | s.Aux1&(oAppend|oNonblock))
				o.ioMu.Unlock()
			} else if s.Aux0 > 2 {
				return unix.EINVAL
			}
			r.ResVal = o.id
			r.Aux = o.flags.Load()
			if s.Flags&sqWantAttr != 0 {
				return j.attrReply(o.path, o, true, r, meta)
			}
			return nil
		}
	}
	start := uint32(0)
	if s.Opcode == opSetattr {
		start = 64
	}
	if uint64(start)+uint64(s.Aux2) > uint64(len(data)) {
		return unix.EINVAL
	}
	name := string(data[start : start+s.Aux2])
	fdOp := s.Aux2 == 0 && o != nil
	p := name
	if fdOp && (s.Opcode == opStat || s.Opcode == opTruncate || s.Opcode == opStatfs || s.Opcode == opAccess) {
		p = o.path
	} else {
		fid := s.NodeID
		if s.Opcode == opRename || s.Opcode == opLink {
			fid = 0
		}
		p, err = j.address(s.OFDID, fid, name)
		if err != nil {
			return err
		}
	}
	if !fdOp {
		o = nil
	}
	follow := s.Flags&sqNofollow == 0
	switch s.Opcode {
	case opOpen:
		return j.open(s, r, p, name, data, meta)
	case opStat:
		a, e := j.attr(p, o, follow)
		if e != nil {
			return e
		}
		if err = put(meta, &a); err != nil {
			return err
		}
		r.ResVal = a.Ino
		r.EpochLo = uint32(a.SlotAnyEpoch)
		r.FlagsPhase |= cqAttr
		return nil
	case opTruncate:
		err = j.truncate(p, o, s.Offset)
	case opSetattr:
		req, _ := decode[OvnfsSetattrReq](data)
		err = j.setattr(p, o, follow, req)
	case opAccess:
		return j.access(p, o, follow, s.Aux0)
	case opReadlink:
		t, e := j.s.b.Readlink(p)
		if e != nil {
			return e
		}
		r.ResLen = uint32(copy(meta, t))
		return nil
	case opRealpath:
		p, err = j.realpath(p)
		if err != nil {
			return err
		}
		if len(meta) < len(p) {
			return unix.ERANGE
		}
		r.ResLen = uint32(copy(meta, p))
		r.ResVal = j.s.b.ID(p)
		return nil
	case opStatfs:
		if _, err := j.attr(p, o, true); err != nil {
			return err
		}
		v, e := j.s.b.Statfs()
		if e != nil {
			return e
		}
		st := OvnfsStatfs{Blocks: v.Blocks, Bfree: v.Free, Bavail: v.Avail, Files: v.Files, Ffree: v.FilesFree, Bsize: v.BlockSize, Frsize: v.BlockSize, Namelen: 255, FSID: uint64(j.s.dev)}
		r.ResLen = 64
		return put(meta, &st)
	case opMkdir, opRmdir, opUnlink, opLink, opSymlink, opMknod, opRename:
		err = j.namespace(s, p, data, r)
	case opGetxattr, opSetxattr, opListxattr, opRemovexattr:
		return j.xattr(s, r, p, o, data, meta)
	default:
		return unix.ENOSYS
	}
	if err != nil {
		return err
	}
	j.s.mark(p)
	if s.Flags&sqWantAttr != 0 || s.MetaOff != 0 && s.MetaLen >= 128 {
		return j.attrReply(p, o, false, r, meta)
	}
	return nil
}

func (j *session) seek(s OvnfsSqe, r *OvnfsCqe, o *ofd) error {
	if o.flags.Load()&oPath != 0 {
		return unix.EBADF
	}
	o.ioMu.Lock()
	defer o.ioMu.Unlock()
	if s.Aux1 != 0 {
		if s.Aux1 != 1 || !o.mode.IsDir() || s.Aux0 != 0 {
			return unix.EINVAL
		}
		if uint64(o.offset) != uint64(s.Aux2)|uint64(s.Aux3)<<32 {
			return unix.EAGAIN
		}
	}
	delta := int64(s.Offset)
	pos := delta
	switch s.Aux0 {
	case 0:
	case 1:
		pos = o.offset + delta
	case 2, 3, 4:
		a, err := j.attr(o.path, o, true)
		if err != nil {
			return err
		}
		if s.Aux0 == 2 {
			pos = int64(a.Size) + delta
		} else {
			if delta < 0 || s.Offset >= a.Size {
				return unix.ENXIO
			}
			if s.Aux0 == 4 {
				pos = int64(a.Size)
			}
		}
	default:
		return unix.EINVAL
	}
	if pos < 0 {
		return unix.EINVAL
	}
	o.offset = pos
	r.ResVal = uint64(pos)
	return nil
}

// openChecked follows a link inside the export, never via an absolute host open.
func (j *session) openChecked(p string, flags int) (billy.File, error) {
	f, err := j.s.b.OpenFile(p, flags|unix.O_NOFOLLOW|unix.O_NONBLOCK, 0)
	if !errors.Is(err, unix.ELOOP) {
		return f, err
	}
	target, err := j.realpath(p)
	if err != nil {
		return nil, err
	}
	return j.s.b.OpenFile(target, flags|unix.O_NOFOLLOW|unix.O_NONBLOCK, 0)
}
func (j *session) truncate(p string, o *ofd, size uint64) error {
	if size > math.MaxInt64 {
		return unix.EINVAL
	}
	if o != nil {
		if o.file == nil || o.flags.Load()&oAccess == 0 {
			return unix.EBADF
		}
		o.ioMu.Lock()
		defer o.ioMu.Unlock()
		return o.file.Truncate(int64(size))
	}
	f, err := j.openChecked(p, os.O_WRONLY)
	if err != nil {
		return err
	}
	defer f.Close()
	return f.Truncate(int64(size))
}
func (j *session) setattr(p string, o *ofd, follow bool, v OvnfsSetattrReq) error {
	if follow && o == nil {
		var e error
		p, e = j.realpath(p)
		if e != nil {
			return e
		}
	}
	if v.Valid&^uint32(setMask) != 0 {
		return unix.ENOTSUP
	}
	a, err := j.attr(p, o, follow)
	if err != nil {
		return err
	}
	if !follow && a.Mode&unix.S_IFMT == unix.S_IFLNK && v.Valid&setSize != 0 {
		return unix.ENOTSUP
	}
	if v.Valid&setMode != 0 {
		if err = j.s.b.Chmod(p, goMode(v.Mode)); err != nil {
			return err
		}
	}
	if v.Valid&(setUID|setGID) != 0 {
		u, g := -1, -1
		if v.Valid&setUID != 0 {
			u = int(int32(v.UID))
		}
		if v.Valid&setGID != 0 {
			g = int(int32(v.GID))
		}
		if follow {
			err = j.s.b.Chown(p, u, g)
		} else {
			err = j.s.b.Lchown(p, u, g)
		}
		if err != nil {
			return err
		}
	}
	if v.Valid&setSize != 0 {
		if err = j.truncate(p, o, v.Size); err != nil {
			return err
		}
	}
	if v.Valid&(setAtime|setAtimeNow|setMtime|setMtimeNow) != 0 {
		var at, mt time.Time
		now := time.Now()
		if v.Valid&setAtime != 0 {
			at = time.Unix(0, v.AtimeNs)
		}
		if v.Valid&setAtimeNow != 0 {
			at = now
		}
		if v.Valid&setMtime != 0 {
			mt = time.Unix(0, v.MtimeNs)
		}
		if v.Valid&setMtimeNow != 0 {
			mt = now
		}
		if err := j.s.b.Chtimes(p, at, mt); err != nil {
			return err
		}
	}
	if v.Valid&(setBirthtime|setBSDFlags) != 0 {
		var birth *time.Time
		var flags *uint32
		if v.Valid&setBirthtime != 0 {
			t := time.Unix(0, v.BirthtimeNs)
			birth = &t
		}
		if v.Valid&setBSDFlags != 0 {
			flags = &v.BSDFlags
		}
		return j.s.b.SetNativeAttrs(p, follow, birth, flags)
	}
	return nil
}
func (j *session) access(p string, o *ofd, follow bool, mask uint32) error {
	if mask > 7 {
		return unix.EINVAL
	}
	a, err := j.attr(p, o, follow)
	if err != nil {
		return err
	}
	if mask == 0 {
		return nil
	}
	mode := a.Mode
	uid := uint32(os.Getuid())
	if uid == 0 {
		if mask&1 != 0 && regular(a) && mode&0111 == 0 {
			return unix.EACCES
		}
		return nil
	}
	if a.UID == uid {
		mode >>= 6
	} else {
		member := a.GID == uint32(os.Getgid())
		if !member {
			groups, _ := os.Getgroups()
			for _, g := range groups {
				if uint32(g) == a.GID {
					member = true
					break
				}
			}
		}
		if member {
			mode >>= 3
		}
	}
	if mode&mask != mask {
		return unix.EACCES
	}
	return nil
}
func (j *session) realpath(p string) (string, error) { return j.resolve(p, false) }
func (j *session) resolve(p string, missingLeaf bool) (string, error) {
	left := p
	prefix := ""
	depth := 0
	for left != "" {
		part, rest, _ := strings.Cut(left, "/")
		left = rest
		switch part {
		case "", ".":
			continue
		case "..":
			prefix = parent(prefix)
			continue
		}
		candidate := path.Join(prefix, part)
		info, err := j.s.b.Lstat(candidate)
		if err != nil {
			if missingLeaf && left == "" && errors.Is(err, os.ErrNotExist) {
				return candidate, nil
			}
			return "", err
		}
		if info.Mode()&os.ModeSymlink == 0 {
			if left != "" && !info.IsDir() {
				return "", unix.ENOTDIR
			}
			prefix = candidate
			continue
		}
		depth++
		if depth > 40 {
			return "", unix.ELOOP
		}
		target, err := j.s.b.Readlink(candidate)
		if err != nil {
			return "", err
		}
		if path.IsAbs(target) {
			if target == j.s.opts.Mount {
				target = ""
			} else {
				var ok bool
				target, ok = strings.CutPrefix(target, j.s.opts.Mount+"/")
				if !ok {
					return "", unix.EXDEV
				}
			}
			prefix = ""
		}
		if rest != "" {
			target += "/" + rest
		}
		left = target
	}
	return prefix, nil
}
func (j *session) namespace(s OvnfsSqe, p string, data []byte, r *OvnfsCqe) error {
	b := j.s.b
	j.s.nsMu.Lock()
	defer j.s.nsMu.Unlock()
	switch s.Opcode {
	case opMkdir:
		if err := b.Mkdir(p, goMode(s.Aux1)); err != nil {
			return err
		}
	case opMknod:
		if s.Aux1&unix.S_IFMT != unix.S_IFIFO && s.Aux1&unix.S_IFMT != unix.S_IFSOCK {
			return unix.ENOTSUP
		}
		if err := b.Mknod(p, goMode(s.Aux1)); err != nil {
			return err
		}
	case opRmdir, opUnlink:
		i, err := b.Lstat(p)
		if err != nil {
			return err
		}
		dir := s.Opcode == opRmdir || s.Aux0 != 0
		if i.IsDir() != dir {
			if dir {
				return unix.ENOTDIR
			}
			return unix.EISDIR
		}
		return b.Remove(p)
	default:
		if uint64(s.Aux2)+uint64(s.Aux3) > uint64(len(data)) || s.Aux3 > 4095 {
			return unix.EINVAL
		}
		other := string(data[s.Aux2 : uint64(s.Aux2)+uint64(s.Aux3)])
		if strings.IndexByte(other, 0) >= 0 {
			return unix.EINVAL
		}
		if s.Opcode == opSymlink {
			if other == "" {
				return unix.ENOENT
			}
			if err := b.Symlink(other, p); err != nil {
				return err
			}
			break
		}
		dst, err := j.address(s.NodeID, 0, other)
		if err != nil {
			return err
		}
		if s.Opcode == opRename {
			switch s.Aux1 {
			case 0:
				err = b.Rename(p, dst)
			case renameNoreplace:
				err = b.RenameNoReplace(p, dst)
			default:
				return unix.ENOTSUP
			}
		} else {
			if s.Aux1 != 0 {
				p, err = j.realpath(p)
				if err != nil {
					return err
				}
			}
			err = b.Link(p, dst)
		}
		if err == nil {
			j.s.mark(dst)
		}
		return err
	}
	r.ResVal = b.ID(p)
	return nil
}
func (j *session) batchStat(s OvnfsSqe, r *OvnfsCqe, data, meta []byte) error {
	if len(data) < 8 {
		return unix.EINVAL
	}
	n := le.Uint32(data)
	if n > 4096 || uint64(n)*136 > uint64(len(meta)) {
		return unix.ERANGE
	}
	req := data[8:]
	if s.DataOff < s.MetaOff+s.MetaLen && s.MetaOff < s.DataOff+s.DataLen {
		req = append([]byte(nil), req...)
	}
	for i := range n {
		if len(req) < 4 {
			return unix.EINVAL
		}
		size := int(le.Uint16(req))
		flags := le.Uint16(req[2:])
		step := (size + 7) &^ 3
		if step > len(req) {
			return unix.EINVAL
		}
		p, err := j.address(s.OFDID, 0, string(req[4:4+size]))
		var a OvnfsAttr
		if err == nil {
			a, err = j.attr(p, nil, (s.Flags|flags)&sqNofollow == 0)
		}
		out := meta[i*136:][:136]
		clear(out[:8])
		le.PutUint32(out, errno(err))
		put(out[8:], &a)
		r.ResLen++
		req = req[step:]
	}
	return nil
}
func (q *queue) lock(s OvnfsSqe, o *ofd, data []byte) error {
	cmd := s.Aux0
	if cmd > 5 || o.flags.Load()&oPath != 0 {
		return unix.EINVAL
	}
	w := heldLock{generation: &q.sess.s.ep.SlotLife[o.slot], life: o.life, owner: q.sess.id, pid: q.sess.pid, end: math.MaxUint64}
	var req OvnfsLockReq
	var block bool
	if cmd < 3 {
		w.owner = o.id
		w.kind = uint16(cmd)
		w.flock = true
		block = s.Aux1&1 == 0
	} else {
		var ok bool
		req, ok = decode[OvnfsLockReq](data)
		if !ok || req.Type > 2 || req.Whence > 2 {
			return unix.EINVAL
		}
		w.kind = req.Type
		off := int64(req.Start)
		switch req.Whence {
		case 1:
			o.ioMu.RLock()
			off += o.offset
			o.ioMu.RUnlock()
		case 2:
			a, err := q.sess.attr(o.path, o, true)
			if err != nil {
				return err
			}
			off += int64(a.Size)
		}
		if off < 0 {
			return unix.EINVAL
		}
		w.start = uint64(off)
		if n := int64(req.Len); n < 0 {
			if n < -off {
				return unix.EINVAL
			}
			w.start = uint64(off + n)
			w.end = uint64(off)
		} else if n > 0 {
			if off > math.MaxInt64-n {
				return unix.EOVERFLOW
			}
			w.end = uint64(off + n)
		}
		if cmd != 3 && (w.kind == 0 && o.flags.Load()&oAccess == oWROnly || w.kind == 1 && o.flags.Load()&oAccess == oRDOnly) {
			return unix.EBADF
		}
		block = cmd == 5
	}
	ctx := q.sess.ctx
	if block {
		var cancel context.CancelFunc
		ctx, cancel = context.WithCancel(ctx)
		k := uint64(q.id)<<32 | uint64(s.CID)
		q.sess.cMu.Lock()
		if q.sess.blocked == nil {
			q.sess.blocked = make(map[uint64]context.CancelFunc)
		}
		if q.sess.blocked[k] != nil {
			q.sess.cMu.Unlock()
			cancel()
			return unix.EINVAL
		}
		q.sess.blocked[k] = cancel
		q.sess.cMu.Unlock()
		defer func() { q.sess.cMu.Lock(); delete(q.sess.blocked, k); q.sess.cMu.Unlock(); cancel() }()
	}
	err := q.sess.s.ofds.locks.apply(ctx, o.fid, w, cmd, block, &req)
	if err == nil && cmd == 3 {
		return put(data, &req)
	}
	return err
}
func (j *session) readDir(s OvnfsSqe, r *OvnfsCqe, o *ofd, data []byte) error {
	if o.flags.Load()&oPath != 0 {
		return unix.EBADF
	}
	if !o.mode.IsDir() {
		return unix.ENOTDIR
	}
	o.ioMu.Lock()
	defer o.ioMu.Unlock()
	if o.list == nil || s.Offset == 0 || o.listFlags != s.Aux0 {
		p, err := j.current(o)
		if err != nil {
			return err
		}
		before := j.s.ep.GlobalEpoch.Load()
		entries, _, _, err := j.s.b.ReadDirBulk(p)
		if err != nil {
			return err
		}
		list := make([]dirItem, 0, len(entries)+2)
		if s.Aux0&1 != 0 {
			for _, d := range []string{".", ".."} {
				name := p
				if d == ".." {
					name = parent(p)
				}
				a, err := j.attr(name, nil, true)
				if err != nil {
					return err
				}
				list = append(list, dirItem{d, a})
			}
		}
		first := len(list)
		for _, e := range entries {
			name := path.Join(p, e.Name())
			snap := j.s.ep.snapshot(o.slot, name)
			if p == "" {
				snap = j.snapshot(name)
			}
			list = append(list, dirItem{e.Name(), j.fillAttr(snap, j.s.b.ChildID(p, e), e)})
		}
		if j.s.ep.GlobalEpoch.Load() != before { // A mutation raced the bulk read. Re-read with per-entry pre-read epoch samples.
			out := list[:first]
			for _, it := range list[first:] {
				a, e := j.attr(path.Join(p, it.name), nil, false)
				if errors.Is(e, os.ErrNotExist) {
					continue
				}
				if e != nil {
					return e
				}
				out = append(out, dirItem{it.name, a})
			}
			list = out
		}
		o.list = list
		o.listFlags = s.Aux0
	}
	if s.Offset > uint64(len(o.list)) {
		return unix.EINVAL
	}
	idx := s.Offset
	for ; idx < uint64(len(o.list)); idx++ {
		it := &o.list[idx]
		n := len(it.name)
		if n > 255 {
			return unix.ENAMETOOLONG
		}
		size := (144 + n + 8) &^ 7
		if size > len(data) {
			if r.Aux == 0 {
				return unix.ERANGE
			}
			break
		}
		a := it.attr
		if s.Aux0&2 == 0 {
			a = OvnfsAttr{Mode: a.Mode, Ino: a.Ino}
		}
		d := OvnfsDirentBulk{Attr: a, Cookie: idx + 1, NameLen: uint16(n), RecLen: uint16(size), DType: uint8(a.Mode >> 12)}
		put(data, &d)
		copy(data[144:], it.name)
		clear(data[144+n : size])
		data = data[size:]
		r.Aux++
		r.ResLen += uint32(size)
	}
	r.ResVal = idx
	if idx == uint64(len(o.list)) {
		r.FlagsPhase |= cqEOF
	} else {
		r.FlagsPhase |= cqMore
	}
	return nil
}
func (j *session) copyRange(s OvnfsSqe, r *OvnfsCqe, data []byte) (err error) {
	req, ok := decode[OvnfsCopyRangeReq](data)
	if !ok || req.Reserved != 0 || s.Aux0&^(copyClone|copyNofollow) != 0 || uint64(req.SrcPathLen)+uint64(req.DstPathLen)+32 > uint64(len(data)) || s.Offset > math.MaxInt64 || req.DstOff > math.MaxInt64 || req.Len > math.MaxInt64 {
		return unix.EINVAL
	}
	var src, dst billy.File
	var srcID, dstID uint64
	var dest string
	if s.OFDID != 0 {
		o, e := j.acquire(s.OFDID)
		if e != nil {
			return e
		}
		defer j.s.ofds.drop(o.id, 1)
		if o.flags.Load()&oAccess == oWROnly || o.file == nil {
			return unix.EBADF
		}
		src = o.file
		srcID = o.fid
	} else {
		p, e := j.address(0, 0, string(data[32:32+req.SrcPathLen]))
		if e != nil {
			return e
		}
		if s.Aux0&copyNofollow != 0 {
			info, e := j.s.b.Lstat(p)
			if e != nil {
				return e
			}
			if info.Mode()&os.ModeSymlink != 0 {
				if s.NodeID != 0 || req.DstPathLen == 0 {
					return unix.EINVAL
				}
				start := 32 + req.SrcPathLen
				dest, e := j.address(0, 0, string(data[start:start+req.DstPathLen]))
				if e != nil {
					return e
				}
				target, e := j.s.b.Readlink(p)
				if e != nil {
					return e
				}
				if e = j.s.b.Symlink(target, dest); e == nil {
					j.s.mark(dest)
				}
				return e
			}
		}
		src, err = j.openChecked(p, os.O_RDONLY)
		if err != nil {
			return err
		}
		defer src.Close()
		srcID = j.s.b.ID(p)
	}
	if s.NodeID != 0 {
		o, e := j.acquire(s.NodeID)
		if e != nil {
			return e
		}
		defer j.s.ofds.drop(o.id, 1)
		if o.flags.Load()&oAccess == 0 || o.file == nil || o.flags.Load()&oAppend != 0 {
			return unix.EBADF
		}
		dst = o.file
		dstID = o.fid
		dest = o.path
	} else {
		if req.DstPathLen == 0 {
			return unix.EINVAL
		}
		start := 32 + req.SrcPathLen
		dest, err = j.address(0, 0, string(data[start:start+req.DstPathLen]))
		if err != nil {
			return err
		}
		sf, ok := src.(interface{ Stat() (os.FileInfo, error) })
		if !ok {
			return unix.ENOTSUP
		}
		info, e := sf.Stat()
		if e != nil {
			return e
		}
		dst, err = j.s.b.OpenFile(dest, os.O_CREATE|os.O_WRONLY|os.O_EXCL, info.Mode().Perm())
		if err != nil {
			return err
		}
		defer func() {
			cerr := dst.Close()
			if err == nil {
				err = cerr
			}
			if err != nil {
				j.s.b.Remove(dest)
			}
		}()
	}
	w, ok := dst.(io.WriterAt)
	if !ok {
		return unix.ENOTSUP
	}
	n := req.Len
	if n == 0 && s.Aux0&copyClone != 0 {
		n = math.MaxInt64 - s.Offset
	}
	if n > math.MaxInt64-s.Offset || n > math.MaxInt64-req.DstOff {
		return unix.EOVERFLOW
	}
	if srcID != 0 && srcID == dstID && s.Offset < req.DstOff+n && req.DstOff < s.Offset+n {
		return unix.EINVAL
	}
	cnt, e := io.Copy(io.NewOffsetWriter(w, int64(req.DstOff)), io.NewSectionReader(src, int64(s.Offset), int64(n)))
	r.ResVal = uint64(cnt)
	if cnt > 0 {
		j.s.mark(dest)
	}
	return e
}

const (
	finderInfo   = "com.apple.FinderInfo"
	resourceFork = "com.apple.ResourceFork"
	maxSidecar   = 16 << 20
)

var be = binary.BigEndian

// parseSidecar preserves opaque AppleDouble entries alongside Finder info, resource forks and ATTR records.
func parseSidecar(raw []byte) (map[string][]byte, map[uint32][]byte, error) {
	attrs := make(map[string][]byte)
	other := make(map[uint32][]byte)
	if len(raw) == 0 {
		return attrs, other, nil
	}
	if len(raw) < 26 || be.Uint32(raw) != 0x51607 || be.Uint32(raw[4:]) != 0x20000 {
		return nil, nil, unix.EIO
	}
	n := int(be.Uint16(raw[24:]))
	if 26+12*n > len(raw) {
		return nil, nil, unix.EIO
	}
	for i := range n {
		entry := raw[26+i*12:]
		id := be.Uint32(entry)
		start, size := uint64(be.Uint32(entry[4:])), uint64(be.Uint32(entry[8:]))
		if start+size > uint64(len(raw)) {
			return nil, nil, unix.EIO
		}
		v := raw[start : start+size]
		switch id {
		case 2:
			if len(v) > 0 {
				attrs[resourceFork] = v
			}
		case 9:
			if len(v) < 32 {
				return nil, nil, unix.EIO
			}
			if !allZero(v[:32]) {
				attrs[finderInfo] = v[:32]
			}
			base := (start + 32 + 3) &^ 3
			if base+36 > start+size {
				continue
			}
			hdr := raw[base:]
			if be.Uint32(hdr) != 0x41545452 {
				if !allZero(raw[base : start+size]) {
					return nil, nil, unix.ENOTSUP
				}
				continue
			}
			cnt := int(be.Uint16(hdr[34:]))
			off := base + 36
			for range cnt {
				if off+11 > start+size {
					return nil, nil, unix.EIO
				}
				p := raw[off:]
				val, sz := uint64(be.Uint32(p)), uint64(be.Uint32(p[4:]))
				l := uint64(p[10])
				if l < 2 || off+11+l > start+size || val+sz > start+size || p[10+l] != 0 {
					return nil, nil, unix.EIO
				}
				name := string(p[11 : 10+l])
				if strings.IndexByte(name, 0) >= 0 {
					return nil, nil, unix.EIO
				}
				attrs[name] = raw[val : val+sz]
				off = (off + 11 + l + 3) &^ 3
			}
		default:
			other[id] = v
		}
	}
	return attrs, other, nil
}
func allZero(b []byte) bool {
	for _, c := range b {
		if c != 0 {
			return false
		}
	}
	return true
}
func encodeSidecar(attrs map[string][]byte, other map[uint32][]byte) ([]byte, error) {
	names := make([]string, 0, len(attrs))
	for k := range attrs {
		if k != finderInfo && k != resourceFork {
			names = append(names, k)
		}
	}
	sort.Strings(names)
	n := 2 + len(other)
	start := 26 + n*12
	base := (start + 32 + 3) &^ 3
	off := base + 36
	for _, k := range names {
		if len(k) > 254 {
			return nil, unix.ERANGE
		}
		off = (off + 12 + len(k) + 3) &^ 3
	}
	dataStart := off
	for _, k := range names {
		off += len(attrs[k])
	}
	finderEnd := off
	total := off + len(attrs[resourceFork])
	for _, v := range other {
		total += len(v)
	}
	if total > maxSidecar {
		return nil, unix.EFBIG
	}
	out := make([]byte, total)
	be.PutUint32(out, 0x51607)
	be.PutUint32(out[4:], 0x20000)
	copy(out[8:24], "Mac OS X        ")
	be.PutUint16(out[24:], uint16(n))
	record := func(i int, id uint32, off, n int) {
		p := out[26+i*12:]
		be.PutUint32(p, id)
		be.PutUint32(p[4:], uint32(off))
		be.PutUint32(p[8:], uint32(n))
	}
	record(0, 9, start, finderEnd-start)
	copy(out[start:start+32], attrs[finderInfo])
	h := out[base:]
	be.PutUint32(h, 0x41545452)
	be.PutUint32(h[8:], uint32(finderEnd))
	be.PutUint32(h[12:], uint32(dataStart))
	be.PutUint32(h[16:], uint32(finderEnd-dataStart))
	be.PutUint16(h[34:], uint16(len(names)))
	p, val := base+36, dataStart
	for _, k := range names {
		v := attrs[k]
		be.PutUint32(out[p:], uint32(val))
		be.PutUint32(out[p+4:], uint32(len(v)))
		out[p+10] = byte(len(k) + 1)
		copy(out[p+11:], k)
		p = (p + 12 + len(k) + 3) &^ 3
		val += copy(out[val:], v)
	}
	record(1, 2, val, len(attrs[resourceFork]))
	val += copy(out[val:], attrs[resourceFork])
	i := 2
	for id, v := range other {
		record(i, id, val, len(v))
		val += copy(out[val:], v)
		i++
	}
	return out, nil
}
func (j *session) xattr(s OvnfsSqe, r *OvnfsCqe, p string, o *ofd, data, meta []byte) error {
	if uint64(s.Aux2)+uint64(s.Aux3) > uint64(len(data)) || s.Aux3 > 255 {
		return unix.EINVAL
	}
	end := s.Aux2 + s.Aux3
	key := string(data[s.Aux2:end])
	if s.Opcode != opListxattr && (key == "" || strings.IndexByte(key, 0) >= 0) {
		return unix.EINVAL
	}
	if _, err := j.attr(p, o, s.Flags&sqNofollow == 0); err != nil {
		return err
	}
	if !j.s.opts.KeepXattrs {
		switch s.Opcode {
		case opListxattr:
			return nil
		case opGetxattr, opRemovexattr:
			return absentAttr
		default:
			return unix.ENOTSUP
		}
	}
	if p == "" {
		return unix.ENOTSUP
	}
	if s.Flags&sqNofollow == 0 {
		var err error
		p, err = j.realpath(p)
		if err != nil {
			return err
		}
	}
	j.s.nsMu.Lock()
	defer j.s.nsMu.Unlock()
	side := path.Join(parent(p), "._"+path.Base(p))
	f, err := j.s.b.OpenFile(side, unix.O_RDONLY|unix.O_NOFOLLOW|unix.O_NONBLOCK, 0)
	var raw []byte
	if err == nil {
		raw, err = io.ReadAll(io.LimitReader(f, maxSidecar+1))
		f.Close()
		if err != nil {
			return err
		}
		if len(raw) > maxSidecar {
			return unix.EFBIG
		}
	} else if !errors.Is(err, os.ErrNotExist) {
		return err
	}
	attrs, other, err := parseSidecar(raw)
	if err != nil {
		return err
	}
	v, exists := attrs[key]
	if s.Offset != 0 {
		if key != resourceFork || (s.Opcode != opGetxattr && s.Opcode != opSetxattr) {
			return unix.EINVAL
		}
		if s.Offset > maxSidecar {
			return unix.EFBIG
		}
		if s.Opcode == opGetxattr {
			v = v[min(s.Offset, uint64(len(v))):]
		}
	}
	switch s.Opcode {
	case opListxattr, opGetxattr:
		if s.Opcode == opGetxattr && !exists {
			return absentAttr
		}
		if s.Opcode == opListxattr {
			keys := make([]string, 0, len(attrs))
			for k := range attrs {
				keys = append(keys, k)
			}
			sort.Strings(keys)
			var out bytes.Buffer
			for _, k := range keys {
				out.WriteString(k)
				out.WriteByte(0)
			}
			v = out.Bytes()
		}
		r.ResLen = uint32(len(v))
		if len(meta) == 0 {
			return nil
		}
		if len(meta) < len(v) {
			return unix.ERANGE
		}
		copy(meta, v)
		return nil
	case opSetxattr:
		if s.Aux1 > 2 {
			return unix.EINVAL
		}
		if s.Aux1 == 1 && exists {
			return unix.EEXIST
		}
		if s.Aux1 == 2 && !exists {
			return absentAttr
		}
		if key == finderInfo && len(data[end:]) != 32 {
			return unix.ERANGE
		}
		if key == resourceFork && s.Offset != 0 {
			n := s.Offset + uint64(len(data[end:]))
			if n > maxSidecar {
				return unix.EFBIG
			}
			merged := make([]byte, max(int(n), len(v)))
			copy(merged, v)
			copy(merged[s.Offset:], data[end:])
			attrs[key] = merged
		} else {
			attrs[key] = data[end:]
		}
	case opRemovexattr:
		if !exists {
			return absentAttr
		}
		delete(attrs, key)
	}
	raw, err = encodeSidecar(attrs, other)
	if err != nil {
		return err
	}
	tmp, err := j.s.b.TempFile(parent(side), "._txn-")
	if err != nil {
		return err
	}
	name := tmp.Name()
	defer j.s.b.Remove(name)
	_, err = tmp.Write(raw)
	cerr := tmp.Close()
	if err != nil {
		return err
	}
	if cerr != nil {
		return cerr
	}
	if err = j.s.b.Rename(name, side); err != nil {
		return err
	}
	a := j.snapshot(p)
	j.s.ep.BumpFile(uint16(a.CheckoutSlot), p)
	j.s.export.Recall(j.s.b.ID(p), p)
	j.s.mark(p)
	return nil
}

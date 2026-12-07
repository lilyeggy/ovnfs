package shmfs

import (
	"sync/atomic"
	"unsafe"
)

const (
	ShmMagic    uint32 = 0x4853564F // "OVSH"
	EpochMagic  uint32 = 0x5045564F // "OVEP"
	CtrlMagic   uint32 = 0x4348564F // "OVHC"
	SlabMagic   uint32 = 0x4253564F // "OVSB"
	ABIMajor    uint16 = 3
	ABIMinor    uint16 = 0
	PageAlign   uint32 = 16384
	Cacheline   uint32 = 128
	SlotCount   uint32 = 4096
	BucketCount uint32 = 16384
	BucketMask  uint32 = BucketCount - 1

	WakeActive   uint32 = 0
	WakeSleeping uint32 = 1
)

// Compile-time size assertions mirroring C11 _Static_assert.
var (
	_ [16384]byte    = [unsafe.Sizeof(OvnfsShmSuperblock{})]byte{}
	_ [0x140000]byte = [unsafe.Sizeof(OvnfsEpochPage{})]byte{}
	_ [1024]byte     = [unsafe.Sizeof(OvnfsReadRoute{})]byte{}
	_ [512]byte      = [unsafe.Sizeof(OvnfsQpCtrl{})]byte{}
	_ [64]byte       = [unsafe.Sizeof(OvnfsSqe{})]byte{}
	_ [32]byte       = [unsafe.Sizeof(OvnfsCqe{})]byte{}
	_ [16]byte       = [unsafe.Sizeof(OvnfsSglDesc{})]byte{}
	_ [128]byte      = [unsafe.Sizeof(OvnfsAttr{})]byte{}
)

// OvnfsShmSuperblock is the fixed-layout shared-memory wire record.
type OvnfsShmSuperblock struct {
	Magic             uint32
	ABIMajor          uint16
	ABIMinor          uint16
	Features          uint64
	RegionSize        uint64
	SessionID         uint64
	EpochOrigin       uint64
	PageSize          uint32
	CachelineSize     uint32
	DaemonPID         uint32
	ClientPID         uint32
	MountDevID        uint32
	NumIOQPs          uint32
	AdminSQDepth      uint32
	AdminCQDepth      uint32
	IOSQDepth         uint32
	IOCQDepth         uint32
	EpochOff          uint32
	EpochSize         uint32
	QPCtrlOff         uint32
	QPCtrlStride      uint32
	RingsOff          uint32
	RingsSize         uint32
	SlabOff           uint32
	SlabSize          uint32
	MaxIOBytes        uint32
	MaxSGLSegs        uint32
	MaxInlineOpenRead uint32
	SpinWindowUS      uint32

	DaemonState       atomic.Uint32
	DaemonGen         atomic.Uint32
	DaemonHeartbeatNs atomic.Uint64
	DaemonOpsDone     atomic.Uint64
	_padDaemon        [104]byte

	ClientState       atomic.Uint32
	ClientFlags       atomic.Uint32
	ClientHeartbeatNs atomic.Uint64
	ClientOpsSub      atomic.Uint64
	_padClient        [104]byte

	MountPrefixLen uint32
	ReservedPrefix uint32
	MountPrefix    [1024]byte
	_padSuper      [16384 - 0x0588]byte
}

// OvnfsEpochPage is the fixed-layout shared-memory wire record.
type OvnfsEpochPage struct {
	Magic       uint32
	Version     uint32
	EpochOrigin uint64
	SlotCount   uint32
	BucketCount uint32
	BucketMask  uint32
	_pad0       [100]byte

	GlobalEpoch atomic.Uint64
	_pad1       [120]byte

	NamespaceEpoch atomic.Uint64
	_pad2          [120]byte

	DaemonAliveSeq atomic.Uint64
	_padHdr        [0x4000 - 0x188]byte

	SlotLife      [SlotCount]atomic.Uint32
	SlotTreeEpoch [SlotCount]atomic.Uint64
	SlotAnyEpoch  [SlotCount]atomic.Uint64
	ChangedWords  [4096]atomic.Uint64
	BucketEpoch   [BucketCount]atomic.Uint64
	Routes        [1024]OvnfsReadRoute
}

// OvnfsReadRoute names an OPEN-approved donor. Readers check Seq and slot
// epochs at admission and, for guarded reads, before publication. A collision
// never grants another handle.
type OvnfsReadRoute struct {
	Seq, Fid, Epoch, Dev, Ino, Size, MtimeNs, PathLen atomic.Uint64
	PathWords                                         [120]atomic.Uint64
}

// OvnfsQpCtrl is the fixed-layout shared-memory wire record.
type OvnfsQpCtrl struct {
	SQTail    atomic.Uint32
	SQMask    uint32
	CQMask    uint32
	QPID      uint32
	SQRingOff uint32
	CQRingOff uint32
	SQBatches atomic.Uint64
	_pad0     [96]byte

	SQHead      atomic.Uint32
	SQWakeState atomic.Uint32
	QPFlags     atomic.Uint32
	SQInflight  atomic.Uint32
	_pad1       [112]byte

	CQTail        atomic.Uint32
	CQCompletions atomic.Uint32
	_pad2         [120]byte

	CQHead      atomic.Uint32
	CQWakeState atomic.Uint32
	_pad3       [120]byte
}

// OvnfsSqe is the fixed-layout shared-memory wire record.
type OvnfsSqe struct {
	Opcode  uint16
	Flags   uint16
	CID     uint32
	OFDID   uint64
	NodeID  uint64
	Offset  uint64
	DataOff uint32
	DataLen uint32
	MetaOff uint32
	MetaLen uint32
	Aux0    uint32
	Aux1    uint32
	Aux2    uint32
	Aux3    uint32
}

// OvnfsCqe is the fixed-layout shared-memory wire record.
type OvnfsCqe struct {
	CID        uint32
	Status     uint32
	ResVal     uint64
	ResLen     uint32
	Aux        uint32
	EpochLo    uint32
	FlagsPhase uint32
}

// OvnfsSglDesc is the fixed-layout shared-memory wire record.
type OvnfsSglDesc struct {
	DataOff  uint32
	Len      uint32
	Flags    uint32
	Reserved uint32
}

// OvnfsAttr is the fixed-layout shared-memory wire record.
type OvnfsAttr struct {
	Ino           uint64
	Size          uint64
	Blocks        uint64
	AtimeNs       int64
	MtimeNs       int64
	CtimeNs       int64
	BirthtimeNs   int64
	Mode          uint32
	Nlink         uint32
	UID           uint32
	GID           uint32
	Rdev          uint32
	Blksize       uint32
	BSDFlags      uint32
	AttrFlags     uint32
	CheckoutSlot  uint32
	CheckoutLife  uint32
	SlotTreeEpoch uint64
	BucketEpoch   uint64
	SlotAnyEpoch  uint64
	Generation    uint64
}

// OvnfsCtrlHdr frames a little-endian control stream message.
type OvnfsCtrlHdr struct {
	Magic           uint32
	Op, Flags       uint16
	Seq, PayloadLen uint32
}

// OvnfsSlabClass describes one size class of client-owned buffers.
type OvnfsSlabClass struct{ BaseOff, SlotSize, SlotCount, Reserved uint32 }

// OvnfsSlabHeader advertises slab geometry to a newly attached client.
type OvnfsSlabHeader struct {
	Magic, NumClasses, SGLArenaOff, SGLArenaSize, DataStartOff uint32
	Reserved                                                   [3]uint32
	Classes                                                    [8]OvnfsSlabClass
}

// OvnfsDirentBulk precedes each NUL-terminated, eight-byte-aligned entry.
type OvnfsDirentBulk struct {
	Attr            OvnfsAttr
	Cookie          uint64
	NameLen, RecLen uint16
	DType, Flags    uint8
	Reserved        uint16
}

// OvnfsSetattrReq selects which metadata fields the server changes.
type OvnfsSetattrReq struct {
	Valid, Mode, UID, GID, BSDFlags, Reserved uint32
	Size                                      uint64
	AtimeNs, MtimeNs, BirthtimeNs             int64
	Reserved2                                 uint64
}

// OvnfsLockReq describes a POSIX byte-range lock.
type OvnfsLockReq struct {
	Start, Len   uint64
	PID          int32
	Type, Whence uint16
	Reserved     uint64
}

// OvnfsCopyRangeReq describes backing-to-backing copies without transferring data to the client.
type OvnfsCopyRangeReq struct {
	DstOff, Len            uint64
	SrcPathLen, DstPathLen uint32
	Reserved               uint64
}

// OvnfsStatfs reports capacity in units of Bsize bytes.
type OvnfsStatfs struct {
	Blocks, Bfree, Bavail, Files, Ffree uint64
	Bsize, Frsize, Namelen, Flags       uint32
	FSID                                uint64
}

var (
	_ [16]byte  = [unsafe.Sizeof(OvnfsCtrlHdr{})]byte{}
	_ [160]byte = [unsafe.Sizeof(OvnfsSlabHeader{})]byte{}
	_ [144]byte = [unsafe.Sizeof(OvnfsDirentBulk{})]byte{}
	_ [64]byte  = [unsafe.Sizeof(OvnfsSetattrReq{})]byte{}
	_ [64]byte  = [unsafe.Sizeof(OvnfsStatfs{})]byte{}
	_ [32]byte  = [unsafe.Sizeof(OvnfsLockReq{})]byte{}
	_ [32]byte  = [unsafe.Sizeof(OvnfsCopyRangeReq{})]byte{}
)

func pathHash(rel string) uint64 {
	h := uint64(14695981039346656037)
	for i := range len(rel) {
		h = (h ^ uint64(rel[i])) * 1099511628211
	}
	return h
}

func bucketOf(h uint64) uint32 { return uint32(h^(h>>32)) & BucketMask }

// PathBucket maps a canonical export-relative path to its global epoch bucket.
func PathBucket(rel string) uint32 { return bucketOf(pathHash(rel)) }

const (
	ctrlAttach = 1 + iota
	ctrlInherit
	ctrlGetMmap
	ctrlExec
	ctrlDetach
	ctrlRetain
	ctrlCancel
	ctrlMmapSync
	ctrlMmapRelease
)
const (
	opNop = 1 + iota
	opPing
	opFlush
	opStats
	opCancel
)
const (
	opOpen = 0x10 + iota
	opDup
	opClose
	opAdopt
	opLock
)
const (
	opRead = 0x20 + iota
	opWrite
	opFsync
	opTruncate
	opSeek
)
const (
	opStat = 0x30 + iota
	opBatchStat
	opSetattr
	opAccess
	opReadlink
	opStatfs
	opRealpath
)
const (
	opMkdir = 0x40 + iota
	opUnlink
	opRmdir
	opRename
	opLink
	opSymlink
	opMknod
	opCopyRange
)
const opReaddir = 0x50
const (
	opGetxattr = 0x60 + iota
	opSetxattr
	opListxattr
	opRemovexattr
)
const (
	sqLink = 1 << iota
	sqDrain
	sqAsync
	sqSGL
	sqPrevOFD
	sqRunOnErr
	sqCurOff
	sqAppend
	sqNofollow
	sqWantAttr
	sqInline
	sqInplace
)
const (
	cqPhase = 1 << iota
	cqEOF
	cqInline
	cqAttr
	cqCanceled
	cqMore
	cqReadRoute
	cqImmutable // OPEN only, in addition to cqReadRoute
)
const (
	oCreate = 1 << (iota + 2)
	oExcl
	oTrunc
	oAppend
	oDirectory
	oNofollow
	oSync
	oDsync
	oNonblock
	oSymlink
	oPath
)
const (
	oRDOnly = 0
	oWROnly = 1
	oRDWR   = 2
	oAccess = 3
)
const (
	maxInlineOpenRead = 3968
	maxSGL            = 16
	maxIO             = 4 << 20
)

// Feature bits advertised by the daemon at attach.
const (
	featLink = 1 << iota
	featDrain
	featAsyncWB
	featSGL
	featInlineOpen
	featBatchStat
	featCopyRange
	featRealFD
	featXattr
	featLocks
	featReadRoute
	supportedFeatures = featLink | featDrain | featAsyncWB | featSGL | featInlineOpen | featBatchStat | featCopyRange | featRealFD | featXattr | featLocks | featReadRoute
)
const (
	setMode = 1 << iota
	setUID
	setGID
	setSize
	setAtime
	setAtimeNow
	setMtime
	setMtimeNow
	setBirthtime
	setBSDFlags
	setMask = setMode | setUID | setGID | setSize | setAtime | setAtimeNow | setMtime | setMtimeNow | setBirthtime | setBSDFlags
)
const (
	inheritKeepToken   = 1
	mmapBackingRO      = 1
	mmapBackingUpperRW = 2
	renameNoreplace    = 1
	renameSwap         = 2
	renameWhiteout     = 4
	copyClone          = 1
	copyNofollow       = 2
)

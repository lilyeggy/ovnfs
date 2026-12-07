//go:build hooktest && (darwin || linux)

package shmfs

import (
	"encoding/json"
	"os/exec"
	"path/filepath"
	"reflect"
	"strings"
	"testing"

	"golang.org/x/sys/unix"
)

// Compare the layout produced by the actual C compiler, not a byte fixture or a copy of the C source.
func TestSHMABI(t *testing.T) {
	bin := filepath.Join(t.TempDir(), "abi_check")
	if msg, err := exec.Command("cc", "-std=c11", "-I../hook/include", "../hook/tests/abi_check.c", "-o", bin).CombinedOutput(); err != nil {
		t.Fatalf("cc: %s: %v", msg, err)
	}
	raw, err := exec.Command(bin).Output()
	if err != nil {
		t.Fatal(err)
	}
	var c map[string]uint64
	if err = json.Unmarshal(raw, &c); err != nil {
		t.Fatal(err)
	}
	norm := func(s string) string { return strings.ToLower(strings.ReplaceAll(s, "_", "")) }
	vals := make(map[string]uint64)
	for k, v := range c {
		vals[norm(k)] = v
	}
	check := func(k string, v uint64) {
		t.Helper()
		key := norm(k)
		if got, ok := vals[key]; !ok || got != v {
			t.Errorf("%s: C %d (found %v), Go %d", k, got, ok, v)
		}
		delete(vals, key)
	}
	types := []any{(*OvnfsShmSuperblock)(nil), (*OvnfsEpochPage)(nil), (*OvnfsReadRoute)(nil), (*OvnfsQpCtrl)(nil), (*OvnfsSqe)(nil), (*OvnfsCqe)(nil), (*OvnfsSglDesc)(nil), (*OvnfsAttr)(nil), (*OvnfsSetattrReq)(nil), (*OvnfsStatfs)(nil), (*OvnfsDirentBulk)(nil), (*OvnfsLockReq)(nil), (*OvnfsCopyRangeReq)(nil), (*OvnfsCtrlHdr)(nil), (*OvnfsSlabClass)(nil), (*OvnfsSlabHeader)(nil)}
	for _, p := range types {
		ty := reflect.TypeOf(p).Elem()
		check("sizeof."+ty.Name(), uint64(ty.Size()))
		for f := range ty.Fields() {
			if f.IsExported() {
				check("offsetof."+ty.Name()+"."+f.Name, uint64(f.Offset))
			}
		}
	}
	check("offsetof.OvnfsDirentBulk.name", 144)
	check("OVNFS_CQE_READ_ROUTE", cqReadRoute)
	check("OVNFS_CQE_IMMUTABLE", cqImmutable)
	check("OVNFS_ROUTE_IMMUTABLE_BIT", routeImmutableBit)
	check("OVNFS_FEAT_READ_ROUTE", featReadRoute)
	for op, name := range opNames {
		if name != "" {
			check("OP_"+name, uint64(op))
		}
	}
	for k, v := range map[string]uint64{
		"OVNFS_SHM_MAGIC": uint64(ShmMagic), "OVNFS_EPOCH_MAGIC": uint64(EpochMagic), "OVNFS_CTRL_MAGIC": uint64(CtrlMagic), "OVNFS_SLAB_MAGIC": uint64(SlabMagic), "OVNFS_ABI_MAJOR": uint64(ABIMajor), "OVNFS_ABI_MINOR": uint64(ABIMinor), "OVNFS_PAGE_ALIGN": uint64(PageAlign), "OVNFS_CACHELINE": uint64(Cacheline), "OVNFS_SLOT_COUNT": uint64(SlotCount), "OVNFS_BUCKET_COUNT": uint64(BucketCount), "OVNFS_BUCKET_MASK": uint64(BucketMask), "OVNFS_WAKE_ACTIVE": uint64(WakeActive), "OVNFS_WAKE_SLEEPING": uint64(WakeSleeping), "CTRL_OP_ATTACH": ctrlAttach, "CTRL_OP_FORK_INHERIT": ctrlInherit, "CTRL_OP_GET_MMAP_FD": ctrlGetMmap, "CTRL_OP_MATERIALIZE_EXEC": ctrlExec, "CTRL_OP_DETACH": ctrlDetach, "CTRL_OP_FORK_RETAIN": ctrlRetain, "CTRL_OP_EXEC_CANCEL": ctrlCancel, "CTRL_OP_MMAP_SYNC": ctrlMmapSync, "CTRL_OP_MMAP_RELEASE": ctrlMmapRelease, "CTRL_INHERIT_KEEP_TOKEN": 1, "MMAP_BACKING_RO": 1, "MMAP_BACKING_UPPER_RW": 2, "OVNFS_RENAME_NOREPLACE": 1, "OVNFS_RENAME_SWAP": 2, "OVNFS_RENAME_WHITEOUT": 4, "OVNFS_COPY_CLONE": 1, "OVNFS_COPY_NOFOLLOW": 2, "OVNFS_O_ACCMODE": oAccess, "OVNFS_O_CREAT": oCreate, "OVNFS_O_EXCL": oExcl, "OVNFS_O_TRUNC": oTrunc, "OVNFS_O_APPEND": oAppend, "OVNFS_O_DIRECTORY": oDirectory, "OVNFS_O_NOFOLLOW": oNofollow, "OVNFS_O_SYNC": oSync, "OVNFS_O_DSYNC": oDsync, "OVNFS_O_NONBLOCK": oNonblock, "OVNFS_O_SYMLINK": oSymlink, "OVNFS_O_PATH": oPath, "OVNFS_SQE_LINK": sqLink, "OVNFS_SQE_DRAIN": sqDrain, "OVNFS_SQE_ASYNC": sqAsync, "OVNFS_SQE_SGL": sqSGL, "OVNFS_SQE_USE_PREV_OFD": sqPrevOFD, "OVNFS_SQE_RUN_ON_ERR": sqRunOnErr, "OVNFS_SQE_USE_CUR_OFF": sqCurOff, "OVNFS_SQE_APPEND": sqAppend, "OVNFS_SQE_NOFOLLOW": sqNofollow, "OVNFS_SQE_WANT_ATTR": sqWantAttr, "OVNFS_SQE_INLINE_READ": sqInline, "OVNFS_SQE_INPLACE_REPLY": sqInplace, "OVNFS_CQE_PHASE_BIT": cqPhase, "OVNFS_CQE_EOF": cqEOF, "OVNFS_CQE_INLINE_DATA": cqInline, "OVNFS_CQE_ATTR_VALID": cqAttr, "OVNFS_CQE_CANCELED": cqCanceled, "OVNFS_CQE_MORE": cqMore, "OVNFS_OK": 0} {
		check(k, v)
	}
	for prefix, names := range map[string]string{"OVNFS_SET_": "MODE UID GID SIZE ATIME ATIME_NOW MTIME MTIME_NOW BIRTHTIME BSD_FLAGS", "OVNFS_FEAT_": "LINK DRAIN ASYNC_WB SGL INLINE_OPEN BATCH_STAT COPY_RANGE REAL_FD XATTR LOCKS"} {
		for i, n := range strings.Fields(names) {
			check(prefix+n, 1<<i)
		}
	}
	for host, wire := range linuxErrno {
		name := unix.ErrnoName(host)
		if host == absentAttr {
			name = "ENODATA"
		}
		if host == unix.ENOTSUP {
			name = "EOPNOTSUPP"
		}
		k := "OVNFS_" + name
		if _, ok := c[k]; ok {
			check(k, uint64(wire))
		}
	}
	for k := range vals {
		t.Errorf("C ABI key not covered by Go mirror: %s", k)
	}
}

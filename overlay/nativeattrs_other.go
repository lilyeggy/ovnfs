//go:build !darwin

package overlay

import (
	"syscall"
	"time"
)

// SetNativeAttrs rejects Darwin-specific creation time and flags on other hosts.
func (*FS) SetNativeAttrs(string, bool, *time.Time, *uint32) error { return syscall.ENOTSUP }

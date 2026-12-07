// Package shmfs serves the ovnfs export through process-private submission and
// completion queues and a daemon-wide, read-only client cache epoch mapping.
package shmfs

import "github.com/stencil-hq/ovnfs/stats"

// Options configures an authenticated hook endpoint on the daemon's export.
type Options struct {
	Mount        string                                // Canonical mount prefix, without a trailing slash.
	StateDir     string                                // Private daemon state directory.
	ArenaSize    int64                                 // Per-session slab target; zero selects 16 MiB.
	NumIOQPs     int                                   // Default number of I/O queues, clamped to 1..16.
	Stats        *stats.Recorder                       // Optional per-operation timing recorder.
	Logf         func(format string, args ...any)      // Optional diagnostic sink.
	KeepXattrs   bool                                  // Persist extended attributes in AppleDouble sidecars, like NFS.
	RefreshMount func(checkout string, paths []string) // Coalesced host mount refresh.
}

package overlay

import (
	"bytes"
	"io"
	"io/fs"
	"os"
	"syscall"

	"github.com/go-git/go-billy/v5"
	"github.com/stencil-hq/ovnfs/internal/ident"
)

// Content is an open read-only regular file served by a [Bottom]: a host file,
// or bytes already in memory such as a cached store blob ([ByteContent]).
type Content interface {
	io.ReadSeekCloser
	io.ReaderAt
}

// FrozenContent is a raw file opened from a private, immutable snapshot.
// A bare *os.File is not equivalent: it may be a live root or store object.
type FrozenContent struct{ *os.File }

// ByteContent serves data as Content without a host file. data must not change
// afterwards; any number of readers may share it.
func ByteContent(data []byte) Content { return byteContent{bytes.NewReader(data)} }

// byteContent closes as a no-op because it holds no host resources.
type byteContent struct{ *bytes.Reader }

// Close releases nothing; the shared bytes stay owned by their cache.
func (byteContent) Close() error { return nil }

// contentFile exposes non-host bottom Content as a read-only billy file.
type contentFile struct {
	Content
	name string
	info os.FileInfo
}

// Name returns the overlay-relative name.
func (c *contentFile) Name() string { return c.name }

// Identity returns the identity of the entry the file was opened as.
func (c *contentFile) Identity() ident.ID { return handleID(c.info) }

// Stat describes the immutable entry opened, even after its name is unlinked.
func (c *contentFile) Stat() (os.FileInfo, error) { return c.info, nil }

// Write fails like a write to a read-only descriptor.
func (c *contentFile) Write([]byte) (int, error) { return 0, c.badDescriptor("write") }

// Truncate fails like a truncate of a read-only descriptor.
func (c *contentFile) Truncate(int64) error { return c.badDescriptor("truncate") }

// Lock is a no-op: in-memory content has no host file to lock and never changes.
func (c *contentFile) Lock() error { return nil }

// Unlock is a no-op, matching Lock.
func (c *contentFile) Unlock() error { return nil }

// badDescriptor reports a mutation through a read-only handle.
func (c *contentFile) badDescriptor(op string) error {
	return &fs.PathError{Op: op, Path: c.name, Err: syscall.EBADF}
}

// InspectReadDonor visits only a proven read-only byte-for-byte backing of
// the already open file. For a guarded donor, expected is the original stat
// and visit may return a revocation to run before switching to captured data.
// Never retain the descriptor or change its metadata, offset or contents.
func InspectReadDonor(opened billy.File, visit func(*os.File, os.FileInfo) func()) {
	switch f := opened.(type) {
	case *file:
		if f.frozen {
			visit(f.File, nil)
		}
	case *contentFile:
		if src, ok := f.Content.(interface {
			InspectReadDonor(func(*os.File, os.FileInfo) func())
		}); ok {
			src.InspectReadDonor(visit)
		}
	}
}

// wrapContent keeps host files on the ordinary descriptor path so locks and
// descriptor-level calls still reach the OS. Other content keeps the opened
// entry's metadata so fstat does not need a path back to it.
func wrapContent(c Content, name string, info os.FileInfo) billy.File {
	switch f := c.(type) {
	case *os.File:
		return &file{File: f, name: name, id: handleID(info)}
	case FrozenContent:
		return &file{File: f.File, name: name, id: handleID(info), frozen: true}
	}
	return &contentFile{Content: c, name: name, info: info}
}

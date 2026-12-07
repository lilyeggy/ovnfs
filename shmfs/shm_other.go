//go:build !linux && !darwin

package shmfs

import (
	"context"
	"errors"

	"github.com/stencil-hq/ovnfs/checkout"
	"github.com/stencil-hq/ovnfs/export"
)

// Server is unavailable on platforms without the hook transport.
type Server struct{}

var unsupported = errors.New("shmfs requires Linux or macOS")

// Listen rejects unsupported hosts before opening a listener.
func Listen(string, *export.Export, *checkout.Registry, Options) (*Server, error) {
	return nil, unsupported
}

// Serve returns the platform error.
func (*Server) Serve() error { return unsupported }

// Close has no resources to release on this platform.
func (*Server) Close() error { return nil }

// Invalidate has no client mappings to update.
func (*Server) Invalidate(string, []string, []string) {}

// Changed has no virtual-root cache to update.
func (*Server) Changed(string, bool) {}

// Retire has no checkout slots to revoke.
func (*Server) Retire(string, uint16) {}

// Quiesce cannot be installed on an unsupported platform.
func (*Server) Quiesce(context.Context) (func(), error) { return nil, unsupported }

// Sessions is zero on an unsupported platform.
func (*Server) Sessions() int { return 0 }

// ActiveOFDs is zero on an unsupported platform.
func (*Server) ActiveOFDs() int { return 0 }

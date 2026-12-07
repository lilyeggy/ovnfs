//go:build !embed_hook || (!linux && !darwin) || (!amd64 && !arm64)

package hooklib

var embeddedLib []byte

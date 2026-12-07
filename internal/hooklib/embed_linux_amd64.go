//go:build embed_hook && linux && amd64

package hooklib

import _ "embed"

//go:embed libovnfs_hook_linux_amd64.so
var embeddedLib []byte

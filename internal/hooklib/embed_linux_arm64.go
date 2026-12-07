//go:build embed_hook && linux && arm64

package hooklib

import _ "embed"

//go:embed libovnfs_hook_linux_arm64.so
var embeddedLib []byte

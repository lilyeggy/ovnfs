//go:build embed_hook && darwin && arm64

package hooklib

import _ "embed"

//go:embed libovnfs_hook_darwin_arm64.dylib
var embeddedLib []byte

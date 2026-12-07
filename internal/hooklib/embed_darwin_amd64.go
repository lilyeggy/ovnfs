//go:build embed_hook && darwin && amd64

package hooklib

import _ "embed"

//go:embed libovnfs_hook_darwin_amd64.dylib
var embeddedLib []byte

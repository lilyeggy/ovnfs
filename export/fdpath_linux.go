package export

import (
	"os"
	"strconv"
)

// HostFilePath returns the kernel's path for the open file description.
func HostFilePath(f *os.File) (string, error) {
	return os.Readlink("/proc/self/fd/" + strconv.Itoa(int(f.Fd())))
}

//go:build !windows

package main

import "syscall"

// diskSpace is the size of the file system holding path and what an
// unprivileged process may still use of it, in bytes.
func diskSpace(path string) (total, free int64, err error) {
	var st syscall.Statfs_t
	if err := syscall.Statfs(path, &st); err != nil {
		return 0, 0, err
	}
	return int64(st.Blocks) * int64(st.Bsize), int64(st.Bavail) * int64(st.Bsize), nil
}

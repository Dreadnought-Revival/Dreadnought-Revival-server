//go:build !linux

package agent

func diskFreeMB(string) int64 { return 0 }

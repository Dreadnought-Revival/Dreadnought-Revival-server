//go:build linux

package server

import (
	"bufio"
	"os"
	"runtime"
	"strconv"
	"strings"
)

// totalMemoryBytes reads MemTotal from /proc/meminfo (inside an LXC this is the
// container's limit, so memory given to the container while dn-dedicated runs
// shows up here at once), or 0.
func totalMemoryBytes() int64 { return memInfoBytes("MemTotal:") }

// availableMemoryBytes reads MemAvailable: what can still be used without
// swapping, reclaimable cache included. 0 when unreadable.
func availableMemoryBytes() int64 { return memInfoBytes("MemAvailable:") }

func memInfoBytes(field string) int64 {
	f, err := os.Open("/proc/meminfo")
	if err != nil {
		return 0
	}
	defer func() { _ = f.Close() }()
	sc := bufio.NewScanner(f)
	for sc.Scan() {
		fields := strings.Fields(sc.Text())
		if len(fields) >= 2 && fields[0] == field {
			kb, err := strconv.ParseInt(fields[1], 10, 64)
			if err != nil {
				return 0
			}
			return kb * 1024
		}
	}
	return 0
}

// usableCPUs counts the CPUs this container may run on now: the cgroup v2
// cpuset ("0-5,8-13" = 12 after the 2026-11-27 power outage took two away), so
// CPUs given or taken while dn-dedicated runs count at once. Go's own count
// (fixed at start) when the file is missing or unreadable.
func usableCPUs() int {
	if b, err := os.ReadFile("/sys/fs/cgroup/cpuset.cpus.effective"); err == nil {
		if n := countCPUList(strings.TrimSpace(string(b))); n > 0 {
			return n
		}
	}
	return runtime.NumCPU()
}

// usedCPUSeconds reads the CPU time used by everything in this container from
// cgroup v2; 0 when unreadable.
func usedCPUSeconds() float64 {
	b, err := os.ReadFile("/sys/fs/cgroup/cpu.stat")
	if err != nil {
		return 0
	}
	for _, line := range strings.Split(string(b), "\n") {
		if v, ok := strings.CutPrefix(line, "usage_usec "); ok {
			n, _ := strconv.ParseFloat(strings.TrimSpace(v), 64)
			return n / 1e6
		}
	}
	return 0
}

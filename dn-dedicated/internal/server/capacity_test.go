package server

import (
	"errors"
	"io"
	"testing"
)

// At the cap, Start refuses before touching the port pool or launching anything.
func TestStartRefusesAtCapacity(t *testing.T) {
	m := NewManager(ManagerConfig{MaxInstances: 1, LogTo: io.Discard})
	m.instances["running"] = &Instance{ID: "running"}
	if !m.AtCapacity() {
		t.Fatal("one running instance with MaxInstances=1 is not reported at capacity")
	}
	if _, err := m.Start(StartOptions{}); !errors.Is(err, ErrAtCapacity) {
		t.Fatalf("Start at capacity = %v, want ErrAtCapacity", err)
	}
	if m.PortsInUse() != 0 {
		t.Fatal("Start at capacity took a port")
	}
}

func TestNoCapWhenZero(t *testing.T) {
	m := NewManager(ManagerConfig{LogTo: io.Discard})
	for i := 0; i < 50; i++ {
		m.instances[string(rune('a'+i))] = &Instance{}
	}
	if m.AtCapacity() {
		t.Fatal("MaxInstances=0 must mean no cap")
	}
}

// On this box: 16 GB gave (16 - 2) / 1.6 = 8; 32 GB gives 19 by memory, capped
// at 14 by its 12 CPUs (2026-12-23).
func TestDefaultMaxInstancesFromMemory(t *testing.T) {
	total := totalMemoryBytes()
	if total <= 0 {
		t.Skip("memory not readable here")
	}
	n := DefaultMaxInstances()
	if n < 1 {
		t.Fatalf("DefaultMaxInstances = %d with %d bytes of memory", n, total)
	}
	t.Logf("MemTotal %.1f GB -> %d battle servers", float64(total)/(1<<30), n)
}

// fakeMemory stands in a machine with the given total and free memory.
func fakeMemory(t *testing.T, totalGB, availGB float64) {
	t.Helper()
	savedTotal, savedAvail := totalMemory, availableMemory
	t.Cleanup(func() { totalMemory, availableMemory = savedTotal, savedAvail })
	totalMemory = func() int64 { return int64(totalGB * (1 << 30)) }
	availableMemory = func() int64 { return int64(availGB * (1 << 30)) }
}

// fakeCPUs stands in the number of usable CPUs.
func fakeCPUs(t *testing.T, n int) {
	t.Helper()
	saved := cpuCount
	t.Cleanup(func() { cpuCount = saved })
	cpuCount = func() int { return n }
}

func running(m *Manager, n int) {
	for i := 0; i < n; i++ {
		m.instances[string(rune('a'+i))] = &Instance{}
	}
}

// The automatic cap follows memory added while running: 16 GB allows 8, the
// same manager on 24 GB allows 14.
func TestAutoCapFollowsMemory(t *testing.T) {
	fakeCPUs(t, 32)
	m := NewManager(ManagerConfig{MaxInstances: AutoMaxInstances, LogTo: io.Discard})
	running(m, 8)
	fakeMemory(t, 16, 4)
	if got := m.MaxInstancesNow(); got != 8 {
		t.Fatalf("16 GB: cap %d, want 8", got)
	}
	if !m.AtCapacity() {
		t.Fatal("16 GB with 8 running is not at capacity")
	}
	fakeMemory(t, 24, 12)
	if got := m.MaxInstancesNow(); got != 14 {
		t.Fatalf("24 GB: cap %d, want 14", got)
	}
	if m.AtCapacity() {
		t.Fatal("24 GB with 8 running still refuses")
	}
	running(m, 14)
	if !m.AtCapacity() {
		t.Fatal("24 GB with 14 running is not at capacity")
	}
}

// Under the cap, a start is still refused while less than one host's memory
// is actually free.
func TestAutoCapRefusesWithoutFreeMemory(t *testing.T) {
	fakeCPUs(t, 32)
	m := NewManager(ManagerConfig{MaxInstances: AutoMaxInstances, LogTo: io.Discard})
	running(m, 3)
	fakeMemory(t, 24, 1.2)
	if !m.AtCapacity() {
		t.Fatal("1.2 GB free, but a new battle server is allowed")
	}
	fakeMemory(t, 24, 0) // unreadable: the arithmetic alone decides
	if m.AtCapacity() {
		t.Fatal("unreadable MemAvailable refused a start under the cap")
	}
}

// A fixed number is not changed by memory, and a fixed cap does not look at
// free memory.
func TestFixedCapIgnoresMemory(t *testing.T) {
	m := NewManager(ManagerConfig{MaxInstances: 5, LogTo: io.Discard})
	fakeMemory(t, 64, 0.5)
	if got := m.MaxInstancesNow(); got != 5 {
		t.Fatalf("fixed cap reads %d, want 5", got)
	}
	running(m, 4)
	if m.AtCapacity() {
		t.Fatal("fixed cap 5 with 4 running refuses")
	}
}

// At most seven battle servers per six CPUs: 32 GB allows 19 by memory, 12
// CPUs cap it at 14; CPUs added while running count at once.
func TestAutoCapLimitedByCPUs(t *testing.T) {
	m := NewManager(ManagerConfig{MaxInstances: AutoMaxInstances, LogTo: io.Discard})
	for _, c := range []struct {
		gb         float64
		cpus, want int
	}{{32, 12, 14}, {32, 14, 16}, {32, 16, 18}, {32, 32, 19}, {24, 16, 14}, {16, 12, 8}, {32, 1, 1}} {
		fakeMemory(t, c.gb, 12)
		fakeCPUs(t, c.cpus)
		if got := m.MaxInstancesNow(); got != c.want {
			t.Errorf("%.0f GB, %d CPUs: cap %d, want %d", c.gb, c.cpus, got, c.want)
		}
	}
}

func TestCountCPUList(t *testing.T) {
	for in, want := range map[string]int{
		"0-5,8-13": 12, "0-15": 16, "3": 1, "0,2,4": 3, "": 0, "x": 0, "5-2": 0,
	} {
		if got := countCPUList(in); got != want {
			t.Errorf("countCPUList(%q) = %d, want %d", in, got, want)
		}
	}
}

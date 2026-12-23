package server

import (
	"errors"
	"io"
	"os"
	"path/filepath"
	"testing"
	"time"
)

// measure feeds the meter ten minutes of a machine using cores with hosts running.
func measure(m *Manager, cores float64, hosts int) {
	now, cpu := time.Unix(1000, 0), 500.0
	for i := 0; i <= 40; i++ {
		m.load.sample(now, cpu, hosts)
		now = now.Add(loadSampleInterval)
		cpu += cores * loadSampleInterval.Seconds()
	}
}

// The automatic limit follows what the running hosts really cost.
func TestAutoLimitFollowsMeasuredCPU(t *testing.T) {
	fakeCPUs(t, 12)
	fakeMemory(t, 64, 40) // room for 38 by memory
	for _, c := range []struct {
		cores       float64
		hosts, want int
	}{
		{9.0, 14, 14}, // 2026-12-23 at 58 frames a second
		{4.5, 14, 29}, // half of that
		{0.3, 3, 36},  // three idle hosts: held at three per CPU
		{11.5, 5, 12}, // something else eats the CPU: held at one per CPU
		{1.0, 2, 18},  // too few hosts to measure: the rule
	} {
		m := NewManager(ManagerConfig{MaxInstances: AutoMaxInstances, LogTo: io.Discard})
		measure(m, c.cores, c.hosts)
		if got := m.MaxInstancesNow(); got != c.want {
			t.Errorf("%.1f cores with %d hosts: limit %d, want %d", c.cores, c.hosts, got, c.want)
		}
	}
}

// Under the limit, a busy processor holds back the next start in automatic
// mode only.
func TestBusyProcessorRefusesStart(t *testing.T) {
	fakeCPUs(t, 12)
	fakeMemory(t, 64, 40)
	m := NewManager(ManagerConfig{MaxInstances: AutoMaxInstances, LogTo: io.Discard})
	running(m, 5)
	measure(m, 11, 5)
	if got := m.refusal(); got != "processor too busy" {
		t.Fatalf("11 of 12 cores in use: refusal %q", got)
	}
	if err := m.SetLimit(20); err != nil {
		t.Fatal(err)
	}
	if m.AtCapacity() {
		t.Fatalf("a set number is held back by the processor: %q", m.refusal())
	}
}

// A number from the dashboard applies at once, outlives a restart, still
// needs free memory, and can be handed back to automatic.
func TestSetLimit(t *testing.T) {
	fakeCPUs(t, 12)
	fakeMemory(t, 32, 12)
	file := filepath.Join(t.TempDir(), "run", "limit.txt")
	cfg := ManagerConfig{MaxInstances: AutoMaxInstances, LimitFile: file, LogTo: io.Discard}
	m := NewManager(cfg)
	running(m, 4)
	if err := m.SetLimit(4); err != nil {
		t.Fatal(err)
	}
	if l := m.Limit(); l.Mode != "fixed" || !l.Dashboard || l.Limit != 4 || l.Auto != 18 || l.Refusing != "limit reached" {
		t.Fatalf("after SetLimit(4): %+v", l)
	}
	if got := NewManager(cfg).MaxInstancesNow(); got != 4 {
		t.Fatalf("after a restart the limit is %d, want 4", got)
	}
	if err := m.SetLimit(25); err != nil {
		t.Fatal(err)
	}
	if m.AtCapacity() {
		t.Fatal("limit 25 with 4 running refuses")
	}
	fakeMemory(t, 32, 1)
	if got := m.refusal(); got != "not enough free memory" {
		t.Fatalf("1 GB free: refusal %q", got)
	}
	for _, n := range []int{0, -2, m.PortCapacity() + 1} {
		var bad ErrBadLimit
		if err := m.SetLimit(n); !errors.As(err, &bad) {
			t.Errorf("SetLimit(%d) = %v", n, err)
		}
	}
	if err := m.SetLimit(AutoMaxInstances); err != nil {
		t.Fatal(err)
	}
	if l := NewManager(cfg).Limit(); l.Mode != "auto" || l.Limit != 18 {
		t.Fatalf("back to automatic: %+v", l)
	}
	if err := os.WriteFile(file, []byte("many\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	if got := NewManager(cfg).MaxInstancesNow(); got != 18 {
		t.Fatalf("unreadable file: limit %d, want 18", got)
	}
}

package server

// The battle-server limit: automatic from what the hardware can carry, or a
// number set on mmogbrain's admin dashboard while running (GET/PUT /limit).

import (
	"fmt"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"time"
)

const (
	loadSampleInterval = 15 * time.Second
	// The averages behind the automatic limit (slow) and the "too busy right
	// now" check (fast).
	loadSlow = 5 * time.Minute
	loadFast = 45 * time.Second

	// GUESS: the operator's rule is that the container never runs at 100% CPU.
	// The limit aims at 80% with every battle server running; above 85% right
	// now no further one starts.
	cpuTargetPercent = 80
	cpuBusyPercent   = 85

	// Fewer running hosts than this say too little about the cost of one.
	minMeasuredHosts = 3
)

// cpuSeconds is the CPU time everything in this container has used; a variable
// so tests can stand in a machine.
var cpuSeconds = usedCPUSeconds

// loadMeter keeps running averages of the cores in use and the hosts running.
type loadMeter struct {
	mu          sync.Mutex
	at          time.Time
	cpu         float64 // cpuSeconds at that time
	valid       bool
	slow, fast  float64 // cores in use
	hosts       float64 // hosts running, averaged like slow
	sampledOnce bool
}

func (l *loadMeter) sample(now time.Time, cpu float64, hosts int) {
	l.mu.Lock()
	defer l.mu.Unlock()
	if cpu <= 0 {
		l.valid, l.sampledOnce = false, false
		return
	}
	dt := now.Sub(l.at).Seconds()
	if l.sampledOnce && dt > 0 && cpu >= l.cpu {
		cores := (cpu - l.cpu) / dt
		if !l.valid {
			l.slow, l.fast, l.hosts, l.valid = cores, cores, float64(hosts), true
		} else {
			a, b := min(dt/loadSlow.Seconds(), 1), min(dt/loadFast.Seconds(), 1)
			l.slow += a * (cores - l.slow)
			l.hosts += a * (float64(hosts) - l.hosts)
			l.fast += b * (cores - l.fast)
		}
	}
	l.at, l.cpu, l.sampledOnce = now, cpu, true
}

func (l *loadMeter) read() (slow, fast, hosts float64, ok bool) {
	l.mu.Lock()
	defer l.mu.Unlock()
	return l.slow, l.fast, l.hosts, l.valid
}

// MeasureLoad samples the machine until stop is closed.
func (m *Manager) MeasureLoad(stop <-chan struct{}) {
	t := time.NewTicker(loadSampleInterval)
	defer t.Stop()
	for {
		m.load.sample(time.Now(), cpuSeconds(), m.running())
		select {
		case <-stop:
			return
		case <-t.C:
		}
	}
}

func (m *Manager) running() int {
	m.mu.RLock()
	defer m.mu.RUnlock()
	return len(m.instances)
}

// memoryLimit is how many hosts the memory holds; 0 = unknown.
func memoryLimit() int {
	total := totalMemory()
	if total <= 0 {
		return 0
	}
	return max(int((total-reservedMemoryBytes)/hostMemoryBytes), 1)
}

// cpuLimit is how many hosts the CPUs carry at cpuTargetPercent, from the CPU
// the running ones were measured to use (the rest of the stack counted in);
// before enough of them run, the rule of three per two CPUs. Kept between one
// and three per CPU: near-empty matches would otherwise promise far too much.
// 0 = unknown.
func (m *Manager) cpuLimit() (n int, measured bool) {
	cpus := cpuCount()
	if cpus <= 0 {
		return 0, false
	}
	slow, _, hosts, ok := m.load.read()
	if !ok || hosts < minMeasuredHosts || slow <= 0 {
		return max(cpus*3/2, 1), false
	}
	n = int(float64(cpus) * cpuTargetPercent / 100 * hosts / slow)
	return min(max(n, cpus), cpus*3), true
}

// autoLimit is the automatic limit now; 0 = no cap (memory not readable).
func (m *Manager) autoLimit() int {
	n := memoryLimit()
	if n == 0 {
		return 0
	}
	if c, _ := m.cpuLimit(); c > 0 {
		n = min(n, c)
	}
	return n
}

// setting is the limit in force as configured: the dashboard's when set, else
// the start-up one.
func (m *Manager) setting() (n int, dashboard bool) {
	m.mu.RLock()
	defer m.mu.RUnlock()
	if m.override != nil {
		return *m.override, true
	}
	return m.cfg.MaxInstances, false
}

// ErrBadLimit is SetLimit's answer to a number outside 1..the port pool.
type ErrBadLimit struct{ Max int }

func (e ErrBadLimit) Error() string {
	return fmt.Sprintf("the limit must be 1 to %d, or %d for automatic", e.Max, AutoMaxInstances)
}

// SetLimit changes the limit while running: a number, or AutoMaxInstances. It
// is stored in LimitFile, so it outlives a restart. Lowering it stops nothing;
// no new battle server starts until enough have finished.
func (m *Manager) SetLimit(n int) error {
	if n != AutoMaxInstances && (n < 1 || n > m.PortCapacity()) {
		return ErrBadLimit{m.PortCapacity()}
	}
	if m.cfg.LimitFile != "" {
		tmp := m.cfg.LimitFile + ".new"
		if err := os.MkdirAll(filepath.Dir(tmp), 0o755); err != nil {
			return err
		}
		if err := os.WriteFile(tmp, []byte(strconv.Itoa(n)+"\n"), 0o644); err != nil {
			return err
		}
		if err := os.Rename(tmp, m.cfg.LimitFile); err != nil {
			return err
		}
	}
	m.mu.Lock()
	m.override = &n
	m.mu.Unlock()
	return nil
}

// loadLimit reads the stored setting; anything unusable is ignored and said.
func (m *Manager) loadLimit() {
	if m.cfg.LimitFile == "" {
		return
	}
	b, err := os.ReadFile(m.cfg.LimitFile)
	if err != nil {
		return
	}
	n, err := strconv.Atoi(strings.TrimSpace(string(b)))
	if err != nil || (n != AutoMaxInstances && (n < 1 || n > m.PortCapacity())) {
		fmt.Fprintf(m.cfg.LogTo, "ignoring %s: not a usable battle server limit\n", m.cfg.LimitFile)
		return
	}
	m.override = &n
}

// refusal says why no further battle server may start now, or "".
//
// The dashboard's number does not switch off the memory check: a host without
// memory gets running matches killed. A number from DN_MAX_INSTANCES is taken
// as it is, as before.
func (m *Manager) refusal() string {
	n, dashboard := m.setting()
	if limit := m.MaxInstancesNow(); limit > 0 && m.running() >= limit {
		return "limit reached"
	}
	if n == AutoMaxInstances || dashboard {
		if avail := availableMemory(); avail > 0 && avail < hostMemoryBytes {
			return "not enough free memory"
		}
	}
	if n == AutoMaxInstances {
		_, fast, _, ok := m.load.read()
		if cpus := cpuCount(); ok && cpus > 0 && fast > float64(cpus)*cpuBusyPercent/100 {
			return "processor too busy"
		}
	}
	return ""
}

// LimitStatus is what GET /limit answers.
type LimitStatus struct {
	Mode        string  `json:"mode"`      // auto, fixed or none
	Dashboard   bool    `json:"dashboard"` // set while running, not at start-up
	Limit       int     `json:"limit"`     // in force now, 0 = none
	Auto        int     `json:"auto"`      // what automatic allows now, 0 = unknown
	ByMemory    int     `json:"by_memory"`
	ByCPU       int     `json:"by_cpu"`
	CPUMeasured bool    `json:"cpu_measured"` // by_cpu comes from the measured use
	Max         int     `json:"max"`          // highest number that can be set
	Running     int     `json:"running"`
	Refusing    string  `json:"refusing"` // why no further one starts now
	CPUs        int     `json:"cpus"`
	CPUUsed     float64 `json:"cpu_used"` // cores, -1 = unknown
	MemoryTotal int64   `json:"memory_total"`
	MemoryFree  int64   `json:"memory_free"`
}

// Limit reports the limit and what it was worked out from.
func (m *Manager) Limit() LimitStatus {
	n, dashboard := m.setting()
	s := LimitStatus{Mode: "fixed", Dashboard: dashboard, Limit: m.MaxInstancesNow(), Auto: m.autoLimit(),
		ByMemory: memoryLimit(), Max: m.PortCapacity(), Running: m.running(), Refusing: m.refusal(),
		CPUs: cpuCount(), CPUUsed: -1, MemoryTotal: totalMemory(), MemoryFree: availableMemory()}
	switch {
	case n == AutoMaxInstances:
		s.Mode = "auto"
	case s.Limit == 0:
		s.Mode = "none"
	}
	s.ByCPU, s.CPUMeasured = m.cpuLimit()
	if _, fast, _, ok := m.load.read(); ok {
		s.CPUUsed = fast
	}
	return s
}

package agent

// "doctor": the checks a host must pass, ending in one real test match without
// players.

import (
	"context"
	"errors"
	"fmt"
	"io"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"time"

	"dn-dedicated/internal/server"
)

const (
	testReadyTimeout = 6 * time.Minute
	testMeasureFor   = 60 * time.Second
	// What a machine needs at least. A battle server takes about 1.6 GB.
	minMemTotalMB = 4 << 10
	minDiskFreeMB = 3 << 10
)

// runDoctor checks the machine and reports to the server. It returns an error
// when the host cannot run matches.
func runDoctor(ctx context.Context, dir, archive string, allowMock bool, out io.Writer) error {
	a, err := newAgent(dir, out)
	if err != nil {
		return err
	}
	a.allowMock, a.archive = allowMock, archive
	_ = os.Remove(filepath.Join(dir, "hashcache.json")) // read every file again
	failed := 0
	check := func(name string, err error, detail string) bool {
		if err != nil {
			failed++
			fmt.Fprintf(out, "  FAIL  %s: %v\n", name, err)
			return false
		}
		fmt.Fprintf(out, "  ok    %s %s\n", name, detail)
		return true
	}

	machine := machineInfo(dir)
	err = nil
	if machine.MemTotalMB < minMemTotalMB {
		err = fmt.Errorf("%d MB, at least %d needed", machine.MemTotalMB, minMemTotalMB)
	}
	check("memory", err, fmt.Sprintf("%d MB", machine.MemTotalMB))
	err = nil
	if machine.DiskFreeMB < minDiskFreeMB && !allowMock {
		err = fmt.Errorf("%d MB free, at least %d needed", machine.DiskFreeMB, minDiskFreeMB)
	}
	check("free disk", err, fmt.Sprintf("%d MB", machine.DiskFreeMB))
	if !allowMock {
		path, err := exec.LookPath("Xvfb")
		check("Xvfb", err, path)
	}
	busy := 0
	for p := a.cfg.PortStart; p <= a.cfg.PortEnd; p++ {
		c, err := net.ListenUDP("udp4", &net.UDPAddr{Port: p})
		if err != nil {
			busy++
			continue
		}
		_ = c.Close()
	}
	err = nil
	if busy > (a.cfg.PortEnd-a.cfg.PortStart)/2 {
		err = fmt.Errorf("%d of the ports are in use", busy)
	}
	check("UDP ports free", err, fmt.Sprintf("%d-%d (%d in use)", a.cfg.PortStart, a.cfg.PortEnd, busy))

	fmt.Fprintln(out, "Comparing the game files with the server's list (a few minutes the first time) ...")
	stop, err := a.prepare(ctx)
	defer stop()
	a.mu.Lock()
	files := a.files
	a.mu.Unlock()
	if files.Total > 0 {
		var ferr error
		if !files.OK() && !allowMock {
			ferr = fmt.Errorf("%d missing, %d changed, e.g. %s", files.Missing, files.Changed, strings.Join(files.Examples, "; "))
		}
		check("game files", ferr, fmt.Sprintf("%d files", files.Total))
	}
	test := SelfTest{At: time.Now().Unix()}
	if check("Wine, display and prefix", err, "") {
		fmt.Fprintln(out, "Running a test match without players ...")
		test = a.testMatch(ctx)
		var terr error
		if !test.OK {
			terr = errors.New(test.Error)
		}
		check("test match", terr, fmt.Sprintf("ready after %.0f s, %.0f%% of a core, %d MB", test.ReadySeconds, test.CPUPercent, test.MemoryMB))
	} else {
		test.Error = clip(fmt.Sprint(err), 300)
	}
	a.mu.Lock()
	a.selfTest = test
	a.mu.Unlock()
	_ = saveJSON(filepath.Join(dir, "selftest.json"), test)
	if err := a.sendInfo(ctx); err != nil {
		fmt.Fprintf(out, "  the results could not be sent to the server: %v\n", err)
	}
	if failed > 0 {
		return fmt.Errorf("%d check(s) failed", failed)
	}
	fmt.Fprintln(out, "All checks passed.")
	return nil
}

// testMatch starts one battle server with nobody on it and measures it. The
// mod's calls are answered with nothing: a host that is not approved gets no
// match data.
func (a *agent) testMatch(ctx context.Context) SelfTest {
	t := SelfTest{At: time.Now().Unix(), Map: "Highlands", Mode: "TDM"}
	fail := func(err error) SelfTest {
		t.Error = clip(err.Error(), 300)
		return t
	}
	matchID := "00000000-0000-4000-8000-000000000000"
	rel, err := startRelay("selftest", matchID, nil, a.logf)
	if err != nil {
		return fail(err)
	}
	defer rel.Close()
	gm, err := checkStartOrder(Order{ID: "selftest", MatchID: matchID, Map: t.Map, Mode: t.Mode, Port: a.cfg.PortStart},
		a.cfg.PortStart, a.cfg.PortEnd)
	if err != nil {
		return fail(err)
	}
	start := time.Now()
	inst, err := a.mgr.Start(server.StartOptions{Map: gm, GameMode: t.Mode, MatchID: matchID, Env: []string{"DN_MMOG_HTTP=" + rel.addr}})
	if err != nil {
		return fail(err)
	}
	defer func() { _ = inst.Stop(15 * time.Second) }()
	for !inst.Ready() {
		select {
		case <-ctx.Done():
			return fail(ctx.Err())
		case <-inst.Done():
			return fail(fmt.Errorf("the battle server exited while starting; see %s", inst.LogPath))
		case <-time.After(500 * time.Millisecond):
		}
		if time.Since(start) > testReadyTimeout {
			return fail(fmt.Errorf("not ready after %s; see %s", testReadyTimeout, inst.LogPath))
		}
	}
	t.ReadySeconds = time.Since(start).Seconds()
	if inst.Mock {
		t.OK = true
		return t
	}
	cpu0, _ := instanceUsage(inst.ID)
	from := time.Now()
	select {
	case <-ctx.Done():
		return fail(ctx.Err())
	case <-inst.Done():
		return fail(fmt.Errorf("the battle server exited; see %s", inst.LogPath))
	case <-time.After(testMeasureFor):
	}
	cpu1, mem := instanceUsage(inst.ID)
	t.CPUPercent = 100 * max(0, cpu1-cpu0) / time.Since(from).Seconds()
	t.MemoryMB = mem
	t.OK = true
	return t
}

// instanceUsage sums CPU seconds and resident memory (MB) of the processes
// tagged with the instance (Linux /proc).
func instanceUsage(id string) (cpu float64, memMB int) {
	const ticksPerSecond = 100 // USER_HZ
	dirs, err := os.ReadDir("/proc")
	if err != nil {
		return 0, 0
	}
	tag := "DN_INSTANCE_ID=" + id + "\x00"
	for _, d := range dirs {
		if _, err := strconv.Atoi(d.Name()); err != nil {
			continue
		}
		env, err := os.ReadFile("/proc/" + d.Name() + "/environ")
		if err != nil || !strings.Contains("\x00"+string(env), "\x00"+tag) {
			continue
		}
		if stat, err := os.ReadFile("/proc/" + d.Name() + "/stat"); err == nil {
			if i := strings.LastIndexByte(string(stat), ')'); i >= 0 {
				f := strings.Fields(string(stat)[i+1:])
				if len(f) > 21 {
					u, _ := strconv.ParseFloat(f[11], 64)
					s, _ := strconv.ParseFloat(f[12], 64)
					rss, _ := strconv.ParseInt(f[21], 10, 64)
					cpu += (u + s) / ticksPerSecond
					memMB += int(rss * int64(os.Getpagesize()) >> 20)
				}
			}
		}
	}
	return cpu, memMB
}

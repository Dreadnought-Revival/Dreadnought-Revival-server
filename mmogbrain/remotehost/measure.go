package remotehost

// UDP reachability, measured by the server. It sends packets only to the
// address the host's signed connection comes from, only to ports the host
// declared, a few of them, and only in answer to an order it gave; the host
// echoes a packet unchanged, so neither side can be used to amplify traffic.

import (
	"encoding/json"
	"net"
	"net/http"
	"sort"
	"strconv"
	"time"
)

const (
	probePackets = 5
	probeTimeout = 1500 * time.Millisecond
)

// probePorts picks up to four ports of a range.
func probePorts(start, end int) []int {
	if start < 1024 || end < start || end > 65535 {
		return nil
	}
	n := end - start
	seen := map[int]bool{}
	var out []int
	for _, p := range []int{start, start + n/3, start + 2*n/3, end} {
		if !seen[p] {
			seen[p] = true
			out = append(out, p)
		}
	}
	return out
}

type probeResult struct {
	ok      bool
	lossPct float64
	rttMs   float64
}

// udpProbe sends nonce packets to ip on ports and counts what comes back.
func udpProbe(ip string, ports []int, nonce string) probeResult {
	addr := net.ParseIP(ip).To4()
	if addr == nil || len(ports) == 0 {
		return probeResult{lossPct: 100}
	}
	conn, err := net.ListenUDP("udp4", nil)
	if err != nil {
		return probeResult{lossPct: 100}
	}
	defer func() { _ = conn.Close() }()
	sent := map[string]time.Time{}
	for i := 0; i < probePackets; i++ {
		for _, p := range ports {
			payload := nonce + "/" + strconv.Itoa(p) + "/" + strconv.Itoa(i)
			sent[payload] = time.Now()
			_, _ = conn.WriteToUDP([]byte(payload), &net.UDPAddr{IP: addr, Port: p})
		}
		time.Sleep(20 * time.Millisecond)
	}
	total := len(sent)
	answered := map[int]bool{}
	var rtts []float64
	_ = conn.SetReadDeadline(time.Now().Add(probeTimeout))
	buf := make([]byte, 128)
	for len(rtts) < total {
		n, from, err := conn.ReadFromUDP(buf)
		if err != nil {
			break
		}
		payload := string(buf[:n])
		at, ok := sent[payload]
		if !ok || !from.IP.Equal(addr) {
			continue
		}
		delete(sent, payload)
		rtts = append(rtts, float64(time.Since(at).Microseconds())/1000)
		answered[from.Port] = true
	}
	res := probeResult{lossPct: 100 * float64(total-len(rtts)) / float64(total), ok: len(answered) == len(ports)}
	if len(rtts) > 0 {
		sort.Float64s(rtts)
		res.rttMs = rtts[len(rtts)/2]
	}
	return res
}

// probe runs the UDP test the server ordered, now that the host listens.
func (m *Manager) probe(w http.ResponseWriter, r *http.Request, body []byte, host Host) {
	var req ProbeReady
	if err := json.Unmarshal(body, &req); err != nil {
		refuse(w, http.StatusBadRequest, "bad request")
		return
	}
	m.mu.Lock()
	p := m.presenceLocked(host.ID)
	if req.ProbeID == "" || req.ProbeID != p.probeID {
		m.mu.Unlock()
		refuse(w, http.StatusConflict, "no such test")
		return
	}
	nonce := p.probeNonce
	var ports []int
	for _, offered := range p.probePorts {
		for _, got := range req.Ports {
			if got == offered {
				ports = append(ports, offered)
				break
			}
		}
	}
	p.probeID = "" // one use
	m.mu.Unlock()
	ip := m.cfg.ClientIP(r)
	if len(ports) == 0 {
		reply(w, map[string]bool{"ok": false})
		return
	}
	res := udpProbe(ip, ports, nonce)
	_, _ = m.cfg.DB().Exec(`UPDATE match_hosts SET udp_ok=?, loss_pct=?, measured_at=? WHERE id=? AND ip=?`,
		res.ok, res.lossPct, stamp(m.now()), host.ID, ip)
	reply(w, map[string]bool{"ok": res.ok})
}

// ProbeNow makes the next poll test the host again.
func (m *Manager) ProbeNow(id string) {
	m.mu.Lock()
	defer m.mu.Unlock()
	p := m.presenceLocked(id)
	p.lastProbe, p.lastPing = time.Time{}, time.Time{}
	select {
	case p.wake <- struct{}{}:
	default:
	}
}

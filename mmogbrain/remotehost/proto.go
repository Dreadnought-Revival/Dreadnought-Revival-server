// Package remotehost is the main server's side of remote match hosts: the
// hosts, their agent API, what the server measures about them, and the choice
// of a host for a match.
package remotehost

// The wire protocol, a copy of dn-dedicated/internal/agent/proto.go
// (that module has no dependencies and cannot be imported); keep the
// two the same. Both test the same signature vector.

import (
	"crypto/ed25519"
	"crypto/rand"
	"crypto/sha256"
	"encoding/base64"
	"encoding/hex"
	"encoding/json"
	"errors"
	"strconv"
	"strings"
)

const (
	APIPrefix = "/hostagent/"

	HeaderKey   = "X-DN-Host-Key"
	HeaderTime  = "X-DN-Time"
	HeaderNonce = "X-DN-Nonce"
	HeaderSig   = "X-DN-Signature"

	// ProtocolVersion is raised when a change needs a newer agent.
	ProtocolVersion = 1
)

// SigningString is what a request's signature covers: method, path, time,
// nonce and the body's hash.
func SigningString(method, path, ts, nonce string, body []byte) []byte {
	sum := sha256.Sum256(body)
	return []byte(strings.Join([]string{"DNHOST1", method, path, ts, nonce, hex.EncodeToString(sum[:])}, "\n"))
}

// Sign returns the four request headers.
func Sign(key ed25519.PrivateKey, method, path string, body []byte, unix int64) (map[string]string, error) {
	nonce := make([]byte, 16)
	if _, err := rand.Read(nonce); err != nil {
		return nil, err
	}
	ts, n := strconv.FormatInt(unix, 10), hex.EncodeToString(nonce)
	sig := ed25519.Sign(key, SigningString(method, path, ts, n, body))
	return map[string]string{
		HeaderKey:   base64.StdEncoding.EncodeToString(key.Public().(ed25519.PublicKey)),
		HeaderTime:  ts,
		HeaderNonce: n,
		HeaderSig:   base64.StdEncoding.EncodeToString(sig),
	}, nil
}

// codeAlphabet leaves out 0/O and 1/I/L.
const codeAlphabet = "23456789ABCDEFGHJKMNPQRSTUVWXYZ"

// ShortCode is the code owner and operator compare, e.g. "K7F-29Q", derived
// from the public key. It tells hosts apart for people; the server identifies
// a host by the whole key.
func ShortCode(pub []byte) string {
	sum := sha256.Sum256(pub)
	out := make([]byte, 0, 7)
	for i := 0; i < 6; i++ {
		if i == 3 {
			out = append(out, '-')
		}
		out = append(out, codeAlphabet[int(sum[i])%len(codeAlphabet)])
	}
	return string(out)
}

// Fingerprint is the public key's SHA-256, for an exact comparison.
func Fingerprint(pub []byte) string {
	sum := sha256.Sum256(pub)
	return hex.EncodeToString(sum[:])
}

// MachineInfo describes the host's machine. Reported, never verified.
type MachineInfo struct {
	OS         string `json:"os"`
	Kernel     string `json:"kernel"`
	Arch       string `json:"arch"`
	CPUModel   string `json:"cpu_model"`
	CPUs       int    `json:"cpus"`
	MemTotalMB int64  `json:"mem_total_mb"`
	DiskFreeMB int64  `json:"disk_free_mb"`
}

// FilesInfo is the game files compared with the server's manifest.
type FilesInfo struct {
	ManifestSHA string   `json:"manifest_sha"` // of the manifest compared with
	Total       int      `json:"total"`
	Missing     int      `json:"missing"`
	Changed     int      `json:"changed"`
	Examples    []string `json:"examples,omitempty"` // a few missing or changed paths
	Digest      string   `json:"digest"`             // over the files as found
	ModSHA      string   `json:"mod_sha"`
}

// SelfTest is the last test match without players.
type SelfTest struct {
	At           int64   `json:"at"`
	OK           bool    `json:"ok"`
	Error        string  `json:"error,omitempty"`
	Map          string  `json:"map,omitempty"`
	Mode         string  `json:"mode,omitempty"`
	ReadySeconds float64 `json:"ready_seconds,omitempty"`
	CPUPercent   float64 `json:"cpu_percent,omitempty"` // of one core
	MemoryMB     int     `json:"memory_mb,omitempty"`
}

// Info is everything a host says about itself.
type Info struct {
	AgentVersion string      `json:"agent_version"`
	Protocol     int         `json:"protocol"`
	WineVersion  string      `json:"wine_version"`
	Machine      MachineInfo `json:"machine"`
	Files        FilesInfo   `json:"files"`
	SelfTest     SelfTest    `json:"self_test"`
	PortStart    int         `json:"port_start"`
	PortEnd      int         `json:"port_end"`
	MaxMatches   int         `json:"max_matches"` // the owner's limit; 0 = automatic only
}

type EnrollReply struct {
	HostID string `json:"host_id"`
	Code   string `json:"code"`
	State  string `json:"state"`
}

// RunningMatch is one battle server the host has.
type RunningMatch struct {
	OrderID string `json:"order_id"`
	Port    int    `json:"port"`
	Ready   bool   `json:"ready"`
	Players int    `json:"players"`
}

type PollRequest struct {
	Version  string         `json:"version"`
	Running  []RunningMatch `json:"running"`
	Limit    int            `json:"limit"` // matches this host can run at once
	CanStart bool           `json:"can_start"`
	CPUUsed  float64        `json:"cpu_used"` // cores
	MemFree  int64          `json:"mem_free_mb"`
}

// Order types.
const (
	OrderStart = "start"
	OrderStop  = "stop"
	OrderPing  = "ping"
	OrderProbe = "probe"
)

// Order is one instruction to a host. Every field is typed and bounded; the
// agent refuses anything outside its own lists.
type Order struct {
	Type string `json:"type"`
	ID   string `json:"id"` // the match order, ping nonce or probe id

	MatchID    string `json:"match_id,omitempty"`
	Mode       string `json:"mode,omitempty"`
	Map        string `json:"map,omitempty"`
	Port       int    `json:"port,omitempty"`
	MaxPlayers int    `json:"max_players,omitempty"`
	FleetTier  int    `json:"fleet_tier,omitempty"`
	TeamSize   int    `json:"team_size,omitempty"`
	TeamAI     string `json:"team_ai,omitempty"`

	Ports []int  `json:"ports,omitempty"` // probe: ports to echo on
	Nonce string `json:"nonce,omitempty"` // probe: what the packets start with
}

type PollReply struct {
	State       string  `json:"state"`
	Orders      []Order `json:"orders"`
	ManifestSHA string  `json:"manifest_sha"`
}

type OrderResult struct {
	OrderID string `json:"order_id"`
	OK      bool   `json:"ok"`
	Error   string `json:"error,omitempty"`
}

type PongRequest struct {
	Nonce string `json:"nonce"`
}

type ProbeReady struct {
	ProbeID string `json:"probe_id"`
	Ports   []int  `json:"ports"`
}

// BattleRequest is one /battle/ call of the mod, relayed.
type BattleRequest struct {
	OrderID string `json:"order_id"`
	Path    string `json:"path"`
	Query   string `json:"query"`
}

// RelayPaths are the /battle/ calls a host may relay.
var RelayPaths = map[string]bool{
	"/battle/botloadout": true,
	"/battle/bots":       true,
	"/battle/havoc":      true,
	"/battle/loadout":    true,
	"/battle/player":     true,
	"/battle/result":     true,
	"/battle/ribbons":    true,
	"/battle/scoring":    true,
	"/battle/tune":       true,
}

// Manifest lists the files a host must have (made from the operator's own
// files; no game data in it) and the mod DLL it must run.
type Manifest struct {
	ModSHA256 string         `json:"mod_sha256"`
	Files     []ManifestFile `json:"files"`
}

type ManifestFile struct {
	Path   string `json:"path"` // relative to the game folder, with "/"
	Size   int64  `json:"size"`
	SHA256 string `json:"sha256"`
}

// PingNonce is n random bytes as hex.
func PingNonce(n int) string {
	b := make([]byte, n)
	_, _ = rand.Read(b)
	return hex.EncodeToString(b)
}

func parseManifest(raw []byte) (Manifest, string, error) {
	var m Manifest
	if err := json.Unmarshal(raw, &m); err != nil {
		return m, "", err
	}
	if len(m.Files) == 0 || len(m.ModSHA256) != 64 {
		return m, "", errors.New("the file list is empty")
	}
	sum := sha256.Sum256(raw)
	return m, hex.EncodeToString(sum[:]), nil
}

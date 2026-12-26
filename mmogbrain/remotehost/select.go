package remotehost

// Which host a match goes to. eligible says whether a host may take a match at
// all; Score ranks those that may. Both are pure.

// MatchSpec is a formed match looking for a host.
type MatchSpec struct {
	Mode, Map                       string
	FleetTier, TeamSize, MaxPlayers int
	TeamAI                          string
	Players                         []string // permanent ids
}

// Candidate is one host as the choice sees it.
type Candidate struct {
	HostID      string
	Owner       string
	State       string
	OperatorRun bool
	Draining    bool
	Connected   bool
	CanStart    bool // the host says it has a free slot
	FilesOK     bool
	SelfTestOK  bool
	Reachable   bool // a recent UDP test came back
	CoolingDown bool // a start just failed
	Running     int  // matches it has now
	AgentLimit  int
	Limit       int // the operator's; 0 = none
	RTTms       float64
	LossPct     float64
	// PlayerPing: measured ping of each player to this host, when known (the
	// launcher does not measure it yet).
	PlayerPing map[string]float64
}

// The maps and modes a host's agent accepts (dn-dedicated internal/agent
// orders.go). Anything else stays on the local host.
var (
	hostMaps  = map[string]bool{"Highlands": true, "Glacier": true, "Gorge": true, "Space": true, "Space02": true, "Skybridge": true, "Amirani": true, "Derelict": true, "Elysium": true, "HVC_Map1": true, "HVC_Map2": true}
	hostModes = map[string]bool{"TDM": true, "TurboTDM": true, "PodTDM": true, "TE": true, "TER": true, "Territory": true, "Onslaught": true, "BC": true, "Havoc": true, "Escalation": true}
)

// Supports reports whether remote hosts can run the mode on the map.
func Supports(mode, mapName string) bool { return hostModes[mode] && hostMaps[mapName] }

// TrialLimit is the most matches a trial host runs at once unless the operator
// sets another number.
const TrialLimit = 2

// slots is how many matches the host may run.
func (c Candidate) slots() int {
	n := c.AgentLimit
	limit := c.Limit
	if limit == 0 && c.State == StateTrial {
		limit = TrialLimit
	}
	if limit > 0 && limit < n {
		n = limit
	}
	return n
}

// eligible returns "" when the host may take the match, else why not.
func eligible(c Candidate, spec MatchSpec) string {
	switch {
	case c.State != StateTrial && c.State != StateTrusted:
		return "not approved"
	case c.Draining:
		return "draining"
	case !c.Connected:
		return "not connected"
	case !c.FilesOK:
		return "game files differ"
	case !c.SelfTestOK:
		return "no passed self-test"
	case !c.Reachable:
		return "UDP ports not reachable"
	case c.CoolingDown:
		return "a start just failed"
	case !c.CanStart || c.Running >= c.slots():
		return "full"
	case len(spec.Players) < 2 && !c.OperatorRun:
		return "one-player match"
	}
	for _, p := range spec.Players {
		if p == c.Owner {
			return "the owner is in the match"
		}
	}
	return ""
}

// Score ranks an eligible host; higher is better. With the players' ping it
// decides by that, else by how the host reaches the main server.
func Score(c Candidate, players []string) float64 {
	var sum, worst float64
	n := 0
	for _, p := range players {
		if ms, ok := c.PlayerPing[p]; ok {
			sum, worst, n = sum+ms, max(worst, ms), n+1
		}
	}
	score := 0.0
	if n > 0 {
		score -= sum/float64(n) + worst/2
	} else {
		score -= c.RTTms / 4
	}
	// GUESS: the weights of loss, load and trust.
	score -= c.LossPct * 10
	if s := c.slots(); s > 0 {
		score -= 40 * float64(c.Running) / float64(s)
	}
	if c.State == StateTrusted || c.OperatorRun {
		score += 10
	}
	return score
}

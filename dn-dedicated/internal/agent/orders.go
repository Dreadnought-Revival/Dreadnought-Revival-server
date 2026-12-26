package agent

// What an order may ask for. The agent keeps its own lists: nothing the
// server sends becomes a path, a command or a free-form argument.

import (
	"errors"
	"fmt"
	"regexp"
	"strings"

	"dn-dedicated/internal/gamedata"
)

// maps: the maps of mmogbrain's matchmaker (matchmaker.go), from the client's
// own map table.
var agentMaps = map[string]string{
	"Highlands": "/Game/Maps/MP/Highlands/MP_Highlands_P",
	"Glacier":   "/Game/Maps/MP/Glacier/MP_Glacier_P",
	"Gorge":     "/Game/Maps/MP/Gorge/MP_Gorge_P",
	"Space":     "/Game/Maps/MP/Space01/MP_Space01_P",
	"Space02":   "/Game/Maps/MP/Space02/MP_Space02_P",
	"Skybridge": "/Game/Maps/MP/Skybridge/MP_Skybridge_P",
	"Amirani":   "/Game/Maps/MP/Amirani/MP_Amirani_P",
	"Derelict":  "/Game/Maps/MP/Derelict/MP_Derelict_P",
	"Elysium":   "/Game/Maps/MP/Paradise/MP_Paradise_P",
	"HVC_Map1":  "/Game/Maps/Havoc/Map1/HVC_Map1_P",
	"HVC_Map2":  "/Game/Maps/Havoc/Map2/HVC_Map2_P",
}

var agentModes = map[string]bool{
	"TDM": true, "TurboTDM": true, "PodTDM": true, "TE": true, "TER": true, "Territory": true,
	"Onslaught": true, "BC": true, "Havoc": true, "Escalation": true,
}

// maxAgentTeamSize and maxAgentPlayers bound an order's numbers. GUESS: no
// queue uses more than 16 a side.
const (
	maxAgentTeamSize = 16
	maxAgentPlayers  = 64
)

var (
	orderIDPattern = regexp.MustCompile(`^[a-z0-9-]{8,64}$`)
	uuidPattern    = regexp.MustCompile(`^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$`)
)

// checkStartOrder says why a start order is refused, or returns its map.
func checkStartOrder(o Order, portStart, portEnd int) (gamedata.Map, error) {
	var none gamedata.Map
	path, ok := agentMaps[o.Map]
	switch {
	case !orderIDPattern.MatchString(o.ID):
		return none, errors.New("bad order id")
	case !uuidPattern.MatchString(o.MatchID):
		return none, errors.New("bad match id")
	case !ok:
		return none, fmt.Errorf("unknown map %q", clip(o.Map, 40))
	case !agentModes[o.Mode]:
		return none, fmt.Errorf("unknown game mode %q", clip(o.Mode, 40))
	case o.Port < portStart || o.Port > portEnd:
		return none, fmt.Errorf("port %d is outside %d-%d", o.Port, portStart, portEnd)
	case o.MaxPlayers < 0 || o.MaxPlayers > maxAgentPlayers:
		return none, errors.New("bad player limit")
	case o.FleetTier != 0 && o.FleetTier != 4 && o.FleetTier != 5:
		return none, errors.New("bad fleet tier")
	case o.TeamSize < 0 || o.TeamSize > maxAgentTeamSize:
		return none, errors.New("bad team size")
	case o.TeamAI != "" && (len(o.TeamAI) != 2 || strings.Trim(o.TeamAI, "01") != ""):
		return none, errors.New("bad team_ai")
	}
	return gamedata.Map{Name: o.Map, Path: path}, nil
}

func clip(s string, n int) string {
	if len(s) > n {
		return s[:n]
	}
	return s
}

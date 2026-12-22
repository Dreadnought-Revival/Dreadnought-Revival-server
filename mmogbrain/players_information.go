package main

// YA_GetPlayersInformation -- other players' rank, captain look, fleet and
// elite state, for the hangar's social screens.
//
// Request: "pids", an ARRAY of 16-byte GUIDs (tag 0x02): the player, then
// their friends, squad and recent players. Reply parser 0x2A28230: root
// "result" "ok" and "infos" [{ID, DisplayInfo, Rank, UnlockedFleetType,
// Elite}], cached on the client by player id. The social data builder
// (0x4276D0) looks every friend and squad member up in that cache; a player
// who is not in it is shown without a rank icon and rank name.
//
// Until 2026-12-22 the ids were read with protocol.ExtractStringFields, which
// skips GUIDs, so the list was always empty and every reply held only the
// requester: no squad member or friend ever had a rank (operator: "the ranks
// are not showing if u are in a squad"; 6,369 of 11,846 requests that day named
// two or more players, all answered with one).

import (
	"database/sql"
	"fmt"
	"strings"
	"time"

	"github.com/sirupsen/logrus"

	"github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/protocol"
)

// maxPlayersInformation bounds one reply (79 ids was the most seen).
const maxPlayersInformation = 256

// playerInformation is one "infos" entry.
type playerInformation struct {
	displayInfo string
	currentXP   int32
	fleetType   int32 // highest unlocked fleet, EYFleetType 1-3
	elite       bool
}

// requestedPlayerIDs reads the asked-for player ids: GUIDs or 32-hex strings,
// in the array or under an id name, without duplicates and zero ids. Without
// any id the request is about the requester.
func requestedPlayerIDs(requesterPID string, payload []byte) []string {
	seen := map[string]bool{}
	var ids []string
	for _, s := range protocol.Scalars(payload) {
		if !s.IsStr {
			continue
		}
		switch s.Name {
		case "", "ID", "PID", "PlayerID", "playerID":
		default:
			continue
		}
		pid := protocol.NormalizePlayerPID(s.Str)
		if pid == "" || seen[pid] {
			continue
		}
		seen[pid] = true
		ids = append(ids, pid)
		if len(ids) == maxPlayersInformation {
			break
		}
	}
	if len(ids) == 0 {
		return []string{normalizedPlayerStatePID(requesterPID)}
	}
	return ids
}

// loadPlayersInformation reads the entries for the given ids in four queries,
// whatever their number. Unknown players are left out. It only reads:
// mmogPlayerStateForPID would create an account for every unknown id and load
// all loadouts, on the one database connection.
func loadPlayersInformation(database *sql.DB, pids []string, now int64) (map[string]playerInformation, error) {
	out := make(map[string]playerInformation, len(pids))
	if len(pids) == 0 {
		return out, nil
	}
	in := "(?" + strings.Repeat(",?", len(pids)-1) + ")"
	args := make([]any, len(pids))
	for i, pid := range pids {
		args[i] = pid
	}
	each := func(query string, args []any, scan func(*sql.Rows) error) error {
		rows, err := database.Query(query, args...)
		if err != nil {
			return err
		}
		defer rows.Close()
		for rows.Next() {
			if err := scan(rows); err != nil {
				return err
			}
		}
		return rows.Err()
	}

	err := each(`SELECT user_id, display_info, current_xp FROM player_state WHERE user_id IN `+in, args, func(rows *sql.Rows) error {
		var pid string
		info := playerInformation{fleetType: 1}
		if err := rows.Scan(&pid, &info.displayInfo, &info.currentXP); err != nil {
			return err
		}
		info.displayInfo = normalizedCaptainDisplayInfo(info.displayInfo)
		out[pid] = info
		return nil
	})
	if err != nil {
		return nil, fmt.Errorf("players information: state: %w", err)
	}

	raiseFleet := func(pid string, fleet int32) {
		if info, ok := out[pid]; ok && fleet > info.fleetType && fleet <= 3 {
			info.fleetType = fleet
			out[pid] = info
		}
	}
	// The same rule as unlockedFleets: a fleet that is active or holds ships,
	// or one whose tiers the player owns a ship of.
	err = each(`SELECT f.user_id, f.fleet_type FROM player_fleets f WHERE f.user_id IN `+in+` AND (f.active<>0 OR EXISTS
		(SELECT 1 FROM player_fleet_loadouts l WHERE l.user_id=f.user_id AND l.fleet_id=f.fleet_id))`, args, func(rows *sql.Rows) error {
		var pid string
		var fleet int32
		if err := rows.Scan(&pid, &fleet); err != nil {
			return err
		}
		raiseFleet(pid, fleet)
		return nil
	})
	if err != nil {
		return nil, fmt.Errorf("players information: fleets: %w", err)
	}
	err = each(`SELECT DISTINCT user_id, precast_loadout_id FROM player_ship_loadouts WHERE user_id IN `+in, args, func(rows *sql.Rows) error {
		var pid string
		var loadout int32
		if err := rows.Scan(&pid, &loadout); err != nil {
			return err
		}
		if tier, ok := shipTierForIDChecked(loadout); ok {
			for fleet, r := range fleetUnlockTiers {
				if tier >= r[0] && tier <= r[1] {
					raiseFleet(pid, fleet)
				}
			}
		}
		return nil
	})
	if err != nil {
		return nil, fmt.Errorf("players information: ships: %w", err)
	}

	err = each(`SELECT user_id FROM player_membership WHERE user_id IN `+in+` AND expires_at > ?`, append(append([]any{}, args...), now), func(rows *sql.Rows) error {
		var pid string
		if err := rows.Scan(&pid); err != nil {
			return err
		}
		if info, ok := out[pid]; ok {
			info.elite = true
			out[pid] = info
		}
		return nil
	})
	if err != nil {
		return nil, fmt.Errorf("players information: membership: %w", err)
	}
	return out, nil
}

func buildMmogPlayersInformationPayload(playerPID string, payload []byte) []byte {
	pids := requestedPlayerIDs(playerPID, payload)
	infos := map[string]playerInformation{}
	if database := currentMmogPlayerStateDB(); database != nil {
		loaded, err := loadPlayersInformation(database, pids, time.Now().Unix())
		if err != nil {
			logrus.WithError(err).Error("mmog: players information not loaded; ranks will be missing")
		} else {
			infos = loaded
		}
	} else {
		for _, pid := range pids { // no database (tests): new accounts
			state := defaultMmogPlayerState(pid)
			infos[pid] = playerInformation{displayInfo: state.displayInfo, currentXP: state.currentXP, fleetType: 1}
		}
	}

	var b []byte
	var stack []int
	b = protocol.AppendStringField(b, "RT", "YA_GetPlayersInformation")
	b = protocol.AppendStringField(b, "result", "ok")
	b, stack = protocol.AppendArrayStart(b, stack, "infos")
	returned := 0
	for _, pid := range pids {
		if info, ok := infos[pid]; ok {
			b, stack = appendMmogPlayerDisplayInfoEntry(b, stack, pid, info)
			returned++
		}
	}
	b, stack = protocol.AppendObjectEnd(b, stack)
	b, _ = protocol.AppendObjectEnd(b, stack)
	logrus.WithFields(logrus.Fields{"requested": len(pids), "returned": returned, "bytes": len(b)}).
		Info("mmog: players information answered")
	return b
}

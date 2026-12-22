package main

import (
	"encoding/json"
	"fmt"
	"hash/fnv"
	"math/rand/v2"
	"net/http"
	"os"
	"path/filepath"
	"regexp"
	"slices"
	"strconv"
	"strings"
	"sync"
	"time"

	dreadconfig "github.com/Dreadnought-Revival/Dreadnought-Revival-server/shared/dreadgameconfig"
	"github.com/sirupsen/logrus"
)

// battleBotLoadoutHandler gives a bot a real player's fit in every
// mode with two teams of ships (the mod's BotAiMode)
// (operator 2026-12-14: "use the skins and loadouts of other players with their
// officer briefings ... random from all players, not the same as the players in
// the current match"; no name changes).
//
// How a bot is fitted (verified 2026-12-14 in the exe): the combat scene
// manager spawns a bot from one FYNPCPawnDataEntry (0xD8 bytes, UYNPCPawnData::
// m_PawnsData) and 0x254B40 copies that entry's weapons, abilities, officer
// perks and vanity parts onto the pawn. The battle-server mod swaps those entry
// fields for the duration of that one call. This endpoint supplies them: one
// random stored loadout of a ship with the bot's EYShipClass and tier, from a
// player who is not in the bot's match and not banned, as asset paths the mod
// loads with StaticLoadObject.
//
// GET /battle/botloadout?class=<EYShipClass>&tier=<1-5>&precast=<hull id>&match=<host -MatchID>
//
// The bot's hull is itself a precast loadout (the mod reads its item id), so a
// loadout of that very ship is preferred; any line ship of the same class and
// tier otherwise ("same_ship=1" or 0 in the reply).
//
// Loopback only. Plain key=value lines (see battleLoadoutHandler); a slot whose
// item has no asset path is left out, so the bot keeps its own for that slot.
// "row" is a short hash of the picked loadout for the host log: no player id.
//
// Hero ships are not offered: their parts are a hero's look, and the bot keeps
// its line hull.
func battleBotLoadoutHandler(w http.ResponseWriter, r *http.Request) {
	if refuseUnlessLoopback(w, r) {
		return
	}
	class, err1 := strconv.Atoi(r.URL.Query().Get("class"))
	tier, err2 := strconv.Atoi(r.URL.Query().Get("tier"))
	if err1 != nil || err2 != nil {
		http.Error(w, "class and tier are required", http.StatusBadRequest)
		return
	}
	precast, _ := strconv.Atoi(r.URL.Query().Get("precast"))
	candidates := botLoadoutCandidates(int32(class), int32(tier))
	exclude := botLoadoutExcluded(r.URL.Query().Get("match"))
	var same, pool []botLoadoutCandidate
	for _, c := range candidates {
		if exclude[c.userID] {
			continue
		}
		pool = append(pool, c)
		if precast != 0 && c.precast == int32(precast) {
			same = append(same, c)
		}
	}
	sameShip := "0"
	if len(same) > 0 {
		pool, sameShip = same, "1"
	}
	if len(pool) == 0 {
		http.Error(w, "no player loadout for this ship class and tier", http.StatusNotFound)
		return
	}
	pick := pool[rand.IntN(len(pool))]
	w.Header().Set("Content-Type", "text/plain; charset=utf-8")
	_, _ = w.Write([]byte("same_ship=" + sameShip + "\n" + pick.body))
}

type botLoadoutCandidate struct {
	userID  string
	precast int32
	body    string
}

var botLoadoutCache struct {
	sync.Mutex
	at    time.Time
	byKey map[[2]int32][]botLoadoutCandidate
}

// botLoadoutCandidates are the stored loadouts of line ships with this
// EYShipClass and tier, with a fitted primary weapon. Rebuilt every 10 minutes:
// a bot spawns about 55 times in one match and the table holds ~13k rows.
func botLoadoutCandidates(class, tier int32) []botLoadoutCandidate {
	botLoadoutCache.Lock()
	defer botLoadoutCache.Unlock()
	if botLoadoutCache.byKey == nil || time.Since(botLoadoutCache.at) > 10*time.Minute {
		if byKey, err := loadBotLoadoutCandidates(); err == nil {
			botLoadoutCache.byKey, botLoadoutCache.at = byKey, time.Now()
		} else {
			logrus.WithError(err).Warn("bot loadouts: could not read player loadouts")
		}
	}
	return botLoadoutCache.byKey[[2]int32{class, tier}]
}

func loadBotLoadoutCandidates() (map[[2]int32][]botLoadoutCandidate, error) {
	database := currentMmogPlayerStateDB()
	if database == nil {
		return nil, fmt.Errorf("no database")
	}
	// Read everything first: the database has ONE connection, so no other
	// query may run while these rows are open.
	type row struct {
		user, display string
		loadoutID     int64
		precast       int32
		ids           [10]int32
	}
	rows, err := database.Query(`SELECT user_id, loadout_id, precast_loadout_id, weapon_primary_id, weapon_secondary_id,
		ability_primary_id, ability_secondary_id, ability_perimeter_id, ability_internal_id,
		perk_com_id, perk_weapon_id, perk_navigation_id, perk_engineer_id, display_info
		FROM player_ship_loadouts WHERE weapon_primary_id > 0`)
	if err != nil {
		return nil, err
	}
	var all []row
	for rows.Next() {
		var x row
		if rows.Scan(&x.user, &x.loadoutID, &x.precast, &x.ids[0], &x.ids[1], &x.ids[2], &x.ids[3], &x.ids[4], &x.ids[5],
			&x.ids[6], &x.ids[7], &x.ids[8], &x.ids[9], &x.display) == nil {
			all = append(all, x)
		}
	}
	if err := rows.Close(); err != nil {
		return nil, err
	}
	if err := rows.Err(); err != nil {
		return nil, err
	}
	// Class and tier from the line hull the loadout is built on (its precast
	// id; every stored row has one, 2026-12-14: 7,295 line, 5,537 hero, none
	// else). ship_id does not do: 15 of its 53 values derive no class.
	hulls := map[int32][2]int32{}
	for _, h := range baseShipLoadouts {
		if class, ok := eyShipClassByKey[h.hullLine]; ok {
			hulls[h.loadoutID] = [2]int32{class, h.tier}
		}
	}
	byKey := map[[2]int32][]botLoadoutCandidate{}
	for _, x := range all {
		hull, ok := hulls[x.precast]
		if !ok {
			continue // a hero ship, or not a known line hull
		}
		class, tier := hull[0], hull[1]
		body := botLoadoutBody(x.ids, x.display)
		if body == "" {
			continue
		}
		h := fnv.New32a()
		_, _ = fmt.Fprintf(h, "%s/%d", x.user, x.loadoutID)
		body = fmt.Sprintf("row=%08x\n", h.Sum32()) + body
		key := [2]int32{class, tier}
		byKey[key] = append(byKey[key], botLoadoutCandidate{userID: x.user, precast: x.precast, body: body})
	}
	return byKey, nil
}

// botLoadoutSlots names the stored columns in FYNPCPawnDataEntry order (SDK
// DreadGame_Structs.h, FYNPCPawnDataEntry): the mod maps each name to its
// entry offset.
var botLoadoutSlots = [10]string{"weapon_primary", "weapon_secondary",
	"ability_primary", "ability_secondary", "ability_perimeter", "ability_internal",
	"perk_first", "perk_weapon", "perk_navigation", "perk_engineer"}

// botLoadoutBody is the key=value text for one stored loadout: class paths for
// weapons, abilities and perks, object paths for the vanity parts. The four
// mesh parts go out as "mesh=" lines; the mod puts each in the slot its own
// m_meshType names (the cooked dump's m_meshType reads 0 for every part, so the
// server cannot sort them).
func botLoadoutBody(ids [10]int32, display string) string {
	var b strings.Builder
	n := 0
	ruleSources := map[string]bool{}
	aliases := map[string]string{}
	for i, id := range ids {
		p := botItemClassPath(id)
		if p == "" {
			continue
		}
		if strings.HasPrefix(botLoadoutSlots[i], "ability_") {
			// A bot only fires a module its controller has a rule for; the
			// mod copies one from a controller that has it (rulesrc lines).
			// No known rule anywhere: the bot keeps its own module.
			family, donor, sources := botAbilityRuleSources(p)
			if len(sources) == 0 {
				continue
			}
			for _, src := range sources {
				ruleSources[src] = true
			}
			if donor != family {
				aliases[family] = donor
			}
		}
		fmt.Fprintf(&b, "%s=%s\n", botLoadoutSlots[i], p)
		n++
	}
	srcs := make([]string, 0, len(ruleSources))
	for src := range ruleSources {
		srcs = append(srcs, src)
	}
	slices.Sort(srcs)
	for _, src := range srcs {
		fmt.Fprintf(&b, "rulesrc=%s\n", src)
	}
	fams := make([]string, 0, len(aliases))
	for f := range aliases {
		fams = append(fams, f)
	}
	slices.Sort(fams)
	for _, f := range fams {
		fmt.Fprintf(&b, "rulealias=%s %s\n", f, aliases[f])
	}
	if n == 0 {
		return ""
	}
	// Ship vanity: "hull#stern#...;emblem;paint;pattern;decal" (exactly five
	// ";" groups, see the display-info notes). Per-ship ids: the middle byte is
	// the ship's EYShipClass; the catalog lists them with 0xFF there.
	groups := strings.Split(display, ";")
	if len(groups) == 5 {
		for _, part := range strings.Split(groups[0], "#") {
			if p := botVanityPath(part, 20); p != "" {
				fmt.Fprintf(&b, "mesh=%s\n", p)
			}
		}
		for i, key := range []string{"emblem", "paint", "pattern", "decal"} {
			if p := botVanityPath(groups[i+1], int32(21+i)); p != "" {
				fmt.Fprintf(&b, "%s=%s\n", key, p)
			}
		}
	}
	return b.String()
}

var botItemPaths struct {
	sync.Once
	byID map[int32]string
}

// botItemClassPath is the class an item id names in ItemIDConversionTable
// ("/Game/X/Y.Default__Y_C" -> "/Game/X/Y.Y_C"), or "" if it has none.
func botItemClassPath(id int32) string {
	if id <= 0 {
		return ""
	}
	botItemPaths.Do(func() {
		botItemPaths.byID = map[int32]string{}
		for _, e := range dreadconfig.GetAllItemIDConversionEntries() {
			pkg, obj, ok := strings.Cut(e.Asset, ".Default__")
			if ok && strings.HasSuffix(obj, "_C") {
				botItemPaths.byID[int32(e.NewItemID)] = pkg + "." + obj
			}
		}
	})
	if p, ok := botItemPaths.byID[id]; ok {
		return p
	}
	return botItemPaths.byID[(id&^0x00FF0000)|0x00FF0000]
}

// botVanityPath is the object path of a ship vanity item of the given
// category (20 mesh part, 21 emblem, 22 paint, 23 pattern, 24 decal).
func botVanityPath(text string, category int32) string {
	id64, err := strconv.ParseInt(strings.TrimSpace(text), 10, 64)
	if err != nil || id64 <= 0 {
		return ""
	}
	id := int32(id64)
	if (id>>24)&0xff != category {
		return ""
	}
	v, ok := dreadconfig.VanityItemByID((id &^ 0x00FF0000) | 0x00FF0000)
	if !ok {
		return ""
	}
	const prefix = "DreadGame/Content/"
	file, ok := strings.CutPrefix(v.File, prefix)
	if !ok || !strings.HasSuffix(file, ".uasset") {
		return ""
	}
	file = strings.TrimSuffix(file, ".uasset")
	return "/Game/" + file + "." + v.Name
}

// botLoadoutExcluded are the players a bot must not copy: everyone in the
// bot's match and every banned account.
func botLoadoutExcluded(matchID string) map[string]bool {
	out := map[string]bool{}
	database := currentMmogPlayerStateDB()
	if database == nil {
		return out
	}
	var users []string
	collect := func(query string, args ...any) {
		rows, err := database.Query(query, args...)
		if err != nil {
			return
		}
		for rows.Next() {
			var u string
			if rows.Scan(&u) == nil {
				users = append(users, u)
			}
		}
		_ = rows.Close()
	}
	if matchID != "" {
		collect(`SELECT s.user_id FROM match_slots s JOIN matches m ON m.id=s.match_id
			WHERE m.battle_match_id=? OR m.id=?`, matchID, matchID)
	}
	collect(`SELECT user_id FROM admin_bans`)
	for _, u := range users {
		out[u] = true
	}
	return out
}

var botAbilityRules struct {
	sync.Once
	table struct {
		Rules   map[string][]string `json:"rules"`
		Similar map[string]string   `json:"similar"`
	}
}

// "_T2" before a trailing "_BP" or at the end (AB_X_Ability_T1 has no _BP);
// same rule as the generator and the mod's AbilityFamily.
var abilityTierSuffix = regexp.MustCompile(`_T\d(_BP)?$`)

// botAbilityRuleSources finds a fire rule for the ability class at path:
// its family (the blueprint name without the tier suffix), the family whose
// rule it uses (itself, or a similar module's when no controller has one --
// GUESS, see scripts/gen-ai-ability-rules.py) and the controller classes that
// carry that rule; from data/ai/ability_rule_controllers.json.
func botAbilityRuleSources(path string) (family, donor string, sources []string) {
	botAbilityRules.Do(func() {
		raw, err := os.ReadFile(filepath.Join(dreadconfig.DataDir(), "ai", "ability_rule_controllers.json"))
		if err != nil {
			logrus.WithError(err).Warn("bot loadouts: no ability rule table; bots keep their own modules")
			return
		}
		if err := json.Unmarshal(raw, &botAbilityRules.table); err != nil {
			logrus.WithError(err).Warn("bot loadouts: unreadable ability rule table; bots keep their own modules")
		}
	})
	_, obj, ok := strings.Cut(path, ".")
	if !ok {
		return "", "", nil
	}
	family = abilityTierSuffix.ReplaceAllString(strings.TrimSuffix(obj, "_C"), "${1}")
	donor = family
	if _, has := botAbilityRules.table.Rules[family]; !has {
		donor = botAbilityRules.table.Similar[family]
	}
	return family, donor, botAbilityRules.table.Rules[donor]
}

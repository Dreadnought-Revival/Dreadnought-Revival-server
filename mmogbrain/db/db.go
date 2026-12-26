package db

import (
	"database/sql"
	"fmt"
	"strings"

	_ "github.com/mattn/go-sqlite3"
)

var migrations = []string{
	`CREATE TABLE IF NOT EXISTS queue_entries (
		id          TEXT PRIMARY KEY,
		user_id     TEXT NOT NULL,
		game_mode   TEXT NOT NULL DEFAULT 'TDM',
		tier_min    INTEGER NOT NULL DEFAULT 1,
		tier_max    INTEGER NOT NULL DEFAULT 5,
		queued_at   TEXT NOT NULL DEFAULT (datetime('now')),
		status      TEXT NOT NULL DEFAULT 'waiting'
	)`,
	`CREATE TABLE IF NOT EXISTS matches (
	    id          TEXT PRIMARY KEY,
	    game_mode   TEXT NOT NULL,
	    map         TEXT NOT NULL,
	    server_ip   TEXT NOT NULL DEFAULT '',
	    server_port INTEGER NOT NULL DEFAULT 0,
	    status      TEXT NOT NULL DEFAULT 'forming',
	    created_at  TEXT NOT NULL DEFAULT (datetime('now')),
	    started_at  TEXT,
	    ended_at    TEXT
	)`,
	`CREATE TABLE IF NOT EXISTS match_slots (
		match_id  TEXT NOT NULL,
		user_id   TEXT NOT NULL,
		team      INTEGER NOT NULL DEFAULT 0,
		joined_at TEXT NOT NULL DEFAULT (datetime('now')),
		PRIMARY KEY (match_id, user_id)
	)`,
	`CREATE TABLE IF NOT EXISTS chat_messages (
		id        TEXT PRIMARY KEY,
		channel   TEXT NOT NULL DEFAULT 'global',
		sender_id TEXT NOT NULL,
		content   TEXT NOT NULL,
		sent_at   TEXT NOT NULL DEFAULT (datetime('now'))
	)`,
	// Friendship is stored as ONE row per pair, not two: pid_a is always the
	// lexicographically smaller id, so a pair cannot end up half-accepted or
	// duplicated by two clients racing. requester_id records who asked, which is
	// what decides whether the other side sees a pending REQUEST or a pending
	// INVITE.
	`CREATE TABLE IF NOT EXISTS player_friends (
		pid_a        TEXT NOT NULL,
		pid_b        TEXT NOT NULL,
		requester_id TEXT NOT NULL,
		state        TEXT NOT NULL DEFAULT 'pending',
		created_at   TEXT NOT NULL DEFAULT (datetime('now')),
		PRIMARY KEY (pid_a, pid_b)
	)`,
	`CREATE TABLE IF NOT EXISTS player_ignores (
		pid        TEXT NOT NULL,
		ignored_id TEXT NOT NULL,
		created_at TEXT NOT NULL DEFAULT (datetime('now')),
		PRIMARY KEY (pid, ignored_id)
	)`,
	`CREATE TABLE IF NOT EXISTS player_state (
	    user_id          TEXT PRIMARY KEY,
	    soft_currency    INTEGER NOT NULL DEFAULT 10000 CHECK (soft_currency >= 0),
	    premium_currency INTEGER NOT NULL DEFAULT 0 CHECK (premium_currency >= 0),  -- Maps to DREAD's "hard_currency"
	    free_xp          INTEGER NOT NULL DEFAULT 0 CHECK (free_xp >= 0),
	    current_xp       INTEGER NOT NULL DEFAULT 0 CHECK (current_xp >= 0),
	    current_rank     INTEGER NOT NULL DEFAULT 1 CHECK (current_rank >= 1),
	    rank_xp          INTEGER NOT NULL DEFAULT 5000,  -- XP required for next rank (e.g., 5000 for Rank 2)
	    display_name     TEXT NOT NULL DEFAULT 'Local' CHECK (length(display_name) <= 32),
	    display_info     TEXT NOT NULL DEFAULT '' CHECK (length(display_info) <= 256),
	    created_at       TEXT NOT NULL DEFAULT (datetime('now')),
	    updated_at       TEXT NOT NULL DEFAULT (datetime('now'))
	)`,
	`CREATE TABLE IF NOT EXISTS player_fleets (
		user_id                   TEXT NOT NULL,
		fleet_id                  INTEGER NOT NULL,
		token                     TEXT NOT NULL,
		display_name              TEXT NOT NULL,
		fleet_type                INTEGER NOT NULL DEFAULT 1,
		active                    INTEGER NOT NULL DEFAULT 0,
		flagship_ship_id          INTEGER NOT NULL DEFAULT 0,
		flagship_loadout_id       INTEGER NOT NULL DEFAULT 0,
		flagship_loadout_index    INTEGER NOT NULL DEFAULT 0,
		created_at                TEXT NOT NULL DEFAULT (datetime('now')),
		updated_at                TEXT NOT NULL DEFAULT (datetime('now')),
		PRIMARY KEY (user_id, fleet_id),
		FOREIGN KEY (user_id) REFERENCES player_state(user_id) ON DELETE CASCADE
	)`,
	`CREATE TABLE IF NOT EXISTS player_ship_loadouts (
	    user_id                  TEXT NOT NULL,
	    loadout_id               INTEGER NOT NULL,
	    native_loadout_id        TEXT NOT NULL,
	    precast_loadout_id       INTEGER NOT NULL,
	    ship_id                  INTEGER NOT NULL,
	    loadout_index            INTEGER NOT NULL DEFAULT 0,    -- First slot
	    loadout_name             TEXT NOT NULL,
	    position                 INTEGER NOT NULL DEFAULT 0,    -- First position
	    active                   INTEGER NOT NULL DEFAULT 0,    -- Inactive by default
	    weapon_primary_id        INTEGER NOT NULL DEFAULT -1,   -- -1 = unset
	    weapon_secondary_id      INTEGER NOT NULL DEFAULT -1,   -- -1 = unset
	    ability_primary_id       INTEGER NOT NULL DEFAULT -1,   -- -1 = unset
	    ability_secondary_id     INTEGER NOT NULL DEFAULT -1,   -- -1 = unset
	    ability_perimeter_id     INTEGER NOT NULL DEFAULT -1,   -- -1 = unset
	    ability_internal_id      INTEGER NOT NULL DEFAULT -1,   -- -1 = unset
	    perk_com_id              INTEGER NOT NULL DEFAULT -1,   -- -1 = unset
	    perk_weapon_id           INTEGER NOT NULL DEFAULT -1,   -- -1 = unset
	    perk_navigation_id       INTEGER NOT NULL DEFAULT -1,   -- -1 = unset
	    perk_engineer_id         INTEGER NOT NULL DEFAULT -1,   -- -1 = unset
	    created_at               TEXT NOT NULL DEFAULT (datetime('now')),
	    updated_at               TEXT NOT NULL DEFAULT (datetime('now')),
	    PRIMARY KEY (user_id, loadout_id),
	    FOREIGN KEY (user_id) REFERENCES player_state(user_id) ON DELETE CASCADE
	)`,
	`CREATE TABLE IF NOT EXISTS player_fleet_loadouts (
	    user_id    TEXT NOT NULL,
	    fleet_id   INTEGER NOT NULL,
	    position   INTEGER NOT NULL DEFAULT 0, 
	    loadout_id INTEGER NOT NULL,
	    PRIMARY KEY (user_id, fleet_id, position),
	    FOREIGN KEY (user_id, fleet_id) REFERENCES player_fleets(user_id, fleet_id) ON DELETE CASCADE,
	    FOREIGN KEY (user_id, loadout_id) REFERENCES player_ship_loadouts(user_id, loadout_id) ON DELETE CASCADE
	)`,
	`CREATE TABLE IF NOT EXISTS player_officers (
	    user_id    TEXT NOT NULL,
	    officer_id TEXT NOT NULL,
	    payload    TEXT NOT NULL DEFAULT '{}', 
	    created_at TEXT NOT NULL DEFAULT (datetime('now')),
	    updated_at TEXT NOT NULL DEFAULT (datetime('now')),
	    PRIMARY KEY (user_id, officer_id),
	    FOREIGN KEY (user_id) REFERENCES player_state(user_id) ON DELETE CASCADE
	)`,
	`CREATE TABLE IF NOT EXISTS player_contracts (
	    user_id      TEXT NOT NULL,
	    contract_id  TEXT NOT NULL,
	    state        TEXT NOT NULL DEFAULT 'active' CHECK (state IN ('active', 'completed', 'expired', 'claimed', 'rerolled')),
	    progress     INTEGER NOT NULL DEFAULT 0,
	    completed_at TEXT,
	    payload      TEXT NOT NULL DEFAULT '{}',
	    created_at   TEXT NOT NULL DEFAULT (datetime('now')),
	    updated_at   TEXT NOT NULL DEFAULT (datetime('now')),
	    PRIMARY KEY (user_id, contract_id),
	    FOREIGN KEY (user_id) REFERENCES player_state(user_id) ON DELETE CASCADE,
	    CHECK (progress >= 0 AND progress <= 100)  -- Progress as percentage
	)`,
	// Goal counters the CLIENT reports. It sends YA_IncrementPlayerStatsCounter
	// with counterId/counterSubId as STRINGS plus an increment -- captured
	// verbatim: counterId="Customize" counterSubId="Captain"/"Ship". Those names
	// are the client's, so storing what it sends is the only way to have the
	// real ones rather than guesses.
	`CREATE TABLE IF NOT EXISTS player_stats_counters (
	    user_id        TEXT NOT NULL,
	    counter_id     TEXT NOT NULL,
	    counter_sub_id TEXT NOT NULL DEFAULT '',
	    value          INTEGER NOT NULL DEFAULT 0,
	    updated_at     TEXT NOT NULL DEFAULT (datetime('now')),
	    PRIMARY KEY (user_id, counter_id, counter_sub_id),
	    FOREIGN KEY (user_id) REFERENCES player_state(user_id) ON DELETE CASCADE
	)`,
	`CREATE TABLE IF NOT EXISTS player_ribbons (
		user_id     TEXT NOT NULL,
		ribbon_type TEXT NOT NULL,
		count       INTEGER NOT NULL DEFAULT 0,
		created_at  TEXT NOT NULL DEFAULT (datetime('now')),
		updated_at  TEXT NOT NULL DEFAULT (datetime('now')),
		PRIMARY KEY (user_id, ribbon_type),
		FOREIGN KEY (user_id) REFERENCES player_state(user_id) ON DELETE CASCADE
	)`,
	`CREATE TABLE IF NOT EXISTS player_season_progress (
		user_id     TEXT NOT NULL,
		season_id   TEXT NOT NULL,
		xp          INTEGER NOT NULL DEFAULT 0,
		level       INTEGER NOT NULL DEFAULT 1,
		created_at  TEXT NOT NULL DEFAULT (datetime('now')),
		updated_at  TEXT NOT NULL DEFAULT (datetime('now')),
		PRIMARY KEY (user_id, season_id),
		FOREIGN KEY (user_id) REFERENCES player_state(user_id) ON DELETE CASCADE
	)`,
	`CREATE TABLE IF NOT EXISTS player_ship_xp (
		user_id     TEXT NOT NULL,
		ship_id     INTEGER NOT NULL,
		xp          INTEGER NOT NULL DEFAULT 0,
		created_at  TEXT NOT NULL DEFAULT (datetime('now')),
		updated_at  TEXT NOT NULL DEFAULT (datetime('now')),
		PRIMARY KEY (user_id, ship_id),
		FOREIGN KEY (user_id) REFERENCES player_state(user_id) ON DELETE CASCADE
	)`,
	`CREATE TABLE IF NOT EXISTS player_purchases (
		user_id     TEXT NOT NULL,
		item_id     INTEGER NOT NULL,
		item_type   TEXT NOT NULL DEFAULT '',
		price_paid  INTEGER NOT NULL DEFAULT 0,
		currency    TEXT NOT NULL DEFAULT 'gp',
		purchased_at TEXT NOT NULL DEFAULT (datetime('now')),
		PRIMARY KEY (user_id, item_id),
		FOREIGN KEY (user_id) REFERENCES player_state(user_id) ON DELETE CASCADE
	)`,
	`CREATE TABLE IF NOT EXISTS player_pve_progress (
		user_id        TEXT NOT NULL,
		mode           TEXT NOT NULL,
		highest_wave   INTEGER NOT NULL DEFAULT 0,
		total_waves    INTEGER NOT NULL DEFAULT 0,
		boss_kills     INTEGER NOT NULL DEFAULT 0,
		total_kills    INTEGER NOT NULL DEFAULT 0,
		best_score     INTEGER NOT NULL DEFAULT 0,
		created_at     TEXT NOT NULL DEFAULT (datetime('now')),
		updated_at     TEXT NOT NULL DEFAULT (datetime('now')),
		PRIMARY KEY (user_id, mode),
		FOREIGN KEY (user_id) REFERENCES player_state(user_id) ON DELETE CASCADE
	)`,
	`CREATE TABLE IF NOT EXISTS player_boss_kills (
		user_id     TEXT NOT NULL,
		boss_id     TEXT NOT NULL,
		kill_count  INTEGER NOT NULL DEFAULT 0,
		first_kill  TEXT,
		last_kill   TEXT,
		created_at  TEXT NOT NULL DEFAULT (datetime('now')),
		updated_at  TEXT NOT NULL DEFAULT (datetime('now')),
		PRIMARY KEY (user_id, boss_id),
		FOREIGN KEY (user_id) REFERENCES player_state(user_id) ON DELETE CASCADE
	)`,
	`CREATE TABLE IF NOT EXISTS player_ai_preferences (
		user_id          TEXT PRIMARY KEY,
		difficulty       TEXT NOT NULL DEFAULT 'Normal',
		ai_behavior      TEXT NOT NULL DEFAULT 'Balanced',
		spawn_rate       REAL NOT NULL DEFAULT 1.0,
		boss_frequency   REAL NOT NULL DEFAULT 1.0,
		created_at       TEXT NOT NULL DEFAULT (datetime('now')),
		updated_at       TEXT NOT NULL DEFAULT (datetime('now')),
		FOREIGN KEY (user_id) REFERENCES player_state(user_id) ON DELETE CASCADE
	)`,
	`CREATE TABLE IF NOT EXISTS player_membership (
		user_id     TEXT PRIMARY KEY,
		expires_at  INTEGER NOT NULL DEFAULT 0,  -- unix epoch seconds; 0 = never purchased / not active
		created_at  TEXT NOT NULL DEFAULT (datetime('now')),
		updated_at  TEXT NOT NULL DEFAULT (datetime('now')),
		FOREIGN KEY (user_id) REFERENCES player_state(user_id) ON DELETE CASCADE
	)`,
	`ALTER TABLE player_state ADD COLUMN login_streak INTEGER NOT NULL DEFAULT 0`,
	`ALTER TABLE player_state ADD COLUMN last_login_date TEXT NOT NULL DEFAULT ''`,
	`CREATE TABLE IF NOT EXISTS player_faction_reputation (
		user_id     TEXT NOT NULL,
		faction_id  INTEGER NOT NULL,
		reputation  INTEGER NOT NULL DEFAULT 0,
		created_at  TEXT NOT NULL DEFAULT (datetime('now')),
		updated_at  TEXT NOT NULL DEFAULT (datetime('now')),
		PRIMARY KEY (user_id, faction_id),
		FOREIGN KEY (user_id) REFERENCES player_state(user_id) ON DELETE CASCADE
	)`,
	// Opaque client-authored save blobs. The client serialises some of its own
	// state (onboarding rule progress, call-to-arms history) into a compressed
	// binary blob, uploads it with YA_SaveGame / YA_SaveCtAData, and expects it
	// back verbatim in the SGD / SCtA fields of YA_PlayerGet. The server never
	// interprets the contents — it is a per-player key/value store.
	`CREATE TABLE IF NOT EXISTS player_save_blobs (
		user_id     TEXT NOT NULL,
		slot        TEXT NOT NULL,  -- 'SGD' (onboarding) or 'SCtA' (call to arms)
		data        BLOB NOT NULL,
		updated_at  TEXT NOT NULL DEFAULT (datetime('now')),
		PRIMARY KEY (user_id, slot),
		FOREIGN KEY (user_id) REFERENCES player_state(user_id) ON DELETE CASCADE
	)`,
	// The battle server behind a match, and when it announced it was hosting.
	//
	// instance_id was previously only written to the log line the matchmaker
	// prints when a match forms, so mmogbrain had no handle on the instance it
	// had just asked for and could not ask the control plane anything about it
	// afterwards. server_ready_at is what that handle buys: the matchmaker polls
	// the instance and stamps this when it reports ready, and the YA_Connect
	// travel push waits for the stamp instead of for a fixed guess at how long a
	// map takes to load.
	`ALTER TABLE matches ADD COLUMN instance_id TEXT NOT NULL DEFAULT ''`,
	`ALTER TABLE matches ADD COLUMN server_ready_at TEXT`,
	// APPEND ONLY, and this entry is why. Adding it in the middle of the list
	// shifted instance_id and server_ready_at from 28/29 to 29/30, so a database
	// that had already recorded 29 re-ran what was now migration 28 and died on
	// "duplicate column name: server_ready_at". The comment above migrate()
	// says the order is load-bearing; it is not decorative.
	//
	// The ship's appearance, exactly as the client exports it:
	// "<mesh>#<mesh>#<mesh>#<mesh>;<emblem>;<paint>;<pattern>;<decal>". Without
	// somewhere to keep it, every customisation a player made was answered with
	// the computed default on the next load -- the ship they built was never the
	// ship they got back.
	`ALTER TABLE player_ship_loadouts ADD COLUMN display_info TEXT NOT NULL DEFAULT ''`,
	// The free XP a weapon/module cost to RESEARCH, kept apart from what it cost
	// to BUY. Since 2026-09-23 research and purchase are two steps (XP, then
	// credits); a bought row used to add the credits onto the research XP in
	// price_paid (12000 = 2000 XP + 10000 CR). Now price_paid is what the
	// purchase cost in `currency`, and research_xp is the XP -- see
	// persistUnlockItem and claimResearchedItem. Rows bought before this
	// migration keep the lumped value; research-only rows are backfilled below.
	`ALTER TABLE player_purchases ADD COLUMN research_xp INTEGER NOT NULL DEFAULT 0`,
	`UPDATE player_purchases SET research_xp=price_paid WHERE currency='freexp'`,
	// The EYFleetType (1 Recruit, 2 Veteran, 3 Legendary) the player queued
	// with. A match is one fleet tier for everyone in it -- the battle server
	// reads it once, from the map URL's FleetTier= option, into the GameState
	// (0x3A5831 -> GameState+0x1D48) -- so the matchmaker only groups players of
	// the same fleet type. See queuedFleetType.
	`ALTER TABLE queue_entries ADD COLUMN fleet_type INTEGER NOT NULL DEFAULT 1`,
	// One row per player per finished match, reported by battle-server-mod at
	// the end of the match (GET /battle/result, battle_result.go). The primary
	// key makes the report idempotent: rewards are granted once.
	`CREATE TABLE IF NOT EXISTS battle_results (
		match_id   TEXT NOT NULL,
		user_id    TEXT NOT NULL,
		team       INTEGER NOT NULL DEFAULT 0,
		outcome    TEXT NOT NULL,
		kills      INTEGER NOT NULL DEFAULT 0,
		deaths     INTEGER NOT NULL DEFAULT 0,
		assists    INTEGER NOT NULL DEFAULT 0,
		damage     INTEGER NOT NULL DEFAULT 0,
		credits    INTEGER NOT NULL DEFAULT 0,
		xp         INTEGER NOT NULL DEFAULT 0,
		created_at TEXT NOT NULL DEFAULT (datetime('now')),
		PRIMARY KEY (match_id, user_id)
	)`,
	// The battle server's own match id (dn-dedicated's -MatchID=, which
	// battle-server-mod reports results under) and the match's EYFleetType, so
	// a reported result can be paid with its fleet battle bonus.
	`ALTER TABLE matches ADD COLUMN battle_match_id TEXT NOT NULL DEFAULT ''`,
	`ALTER TABLE matches ADD COLUMN fleet_type INTEGER NOT NULL DEFAULT 1`,
	`ALTER TABLE battle_results ADD COLUMN fleet_type INTEGER NOT NULL DEFAULT 0`,
	// The client's own bug reports (YA_LogSpecial, client_reports.go).
	`CREATE TABLE IF NOT EXISTS client_reports (
		id         INTEGER PRIMARY KEY AUTOINCREMENT,
		user_id    TEXT NOT NULL,
		type       TEXT NOT NULL DEFAULT '',
		name       TEXT NOT NULL DEFAULT '',
		desc       TEXT NOT NULL DEFAULT '',
		created_at TEXT NOT NULL DEFAULT (datetime('now'))
	)`,
	// Career goal stages a player has claimed (YA_ClaimCareerGoal,
	// career_claims.go): claimed_stages is a count, reported as claimed_stage.
	`CREATE TABLE IF NOT EXISTS player_career_claims (
		user_id        TEXT NOT NULL,
		goal_id        TEXT NOT NULL,
		claimed_stages INTEGER NOT NULL DEFAULT 0,
		updated_at     TEXT NOT NULL DEFAULT (datetime('now')),
		PRIMARY KEY (user_id, goal_id)
	)`,
	// Friend and ignore ids were stored in mixed forms (dashed and undashed);
	// normalise to 32 lowercase hex, keeping pid_a <= pid_b (social.go
	// socialID/friendPairKey).
	`UPDATE player_friends SET
		pid_a = min(lower(replace(pid_a,'-','')), lower(replace(pid_b,'-',''))),
		pid_b = max(lower(replace(pid_a,'-','')), lower(replace(pid_b,'-',''))),
		requester_id = lower(replace(requester_id,'-',''))`,
	`UPDATE player_ignores SET pid = lower(replace(pid,'-','')), ignored_id = lower(replace(ignored_id,'-',''))`,
	// A squad queues as one party (squads.go): the matchmaker places a party
	// whole, on one team. '' = queued alone.
	`ALTER TABLE queue_entries ADD COLUMN party_id TEXT NOT NULL DEFAULT ''`,
	// The client's telemetry (YA_Analytics*, YA_GameModeEvent; telemetry.go):
	// every field as sent, a one-line summary, and the battle it belongs to.
	`CREATE TABLE IF NOT EXISTS client_telemetry (
		id         INTEGER PRIMARY KEY AUTOINCREMENT,
		user_id    TEXT NOT NULL,
		rt         TEXT NOT NULL,
		battle_id  TEXT NOT NULL DEFAULT '',
		summary    TEXT NOT NULL DEFAULT '',
		fields     TEXT NOT NULL DEFAULT '[]',
		created_at TEXT NOT NULL DEFAULT (datetime('now'))
	)`,
	`CREATE INDEX IF NOT EXISTS client_telemetry_created ON client_telemetry(created_at)`,
	`CREATE INDEX IF NOT EXISTS client_telemetry_user ON client_telemetry(user_id, id)`,
	// flagship_loadout_index is the flagship ship's own loadout slot; the
	// 2026-10-03 flagship fix stored the fleet place instead, which crashed
	// clients (an unchecked array index). Reset it from the loadout.
	`UPDATE player_fleets SET flagship_loadout_index = COALESCE((SELECT l.loadout_index FROM player_ship_loadouts l
		WHERE l.user_id=player_fleets.user_id AND l.loadout_id=player_fleets.flagship_loadout_id), 0)`,
	// A ship's second loadout, "LOADOUT B" (loadout_variants.go): one row per
	// ship once the player first saves it, keyed by the client's
	// LoadoutSlotNum (2 = B). Loadout A stays in player_ship_loadouts.
	`CREATE TABLE IF NOT EXISTS player_ship_loadout_variants (
		user_id              TEXT NOT NULL,
		loadout_id           INTEGER NOT NULL,
		slot                 INTEGER NOT NULL,
		loadout_name         TEXT NOT NULL DEFAULT '',
		weapon_primary_id    INTEGER NOT NULL DEFAULT -1,
		weapon_secondary_id  INTEGER NOT NULL DEFAULT -1,
		ability_primary_id   INTEGER NOT NULL DEFAULT -1,
		ability_secondary_id INTEGER NOT NULL DEFAULT -1,
		ability_perimeter_id INTEGER NOT NULL DEFAULT -1,
		ability_internal_id  INTEGER NOT NULL DEFAULT -1,
		perk_com_id          INTEGER NOT NULL DEFAULT -1,
		perk_weapon_id       INTEGER NOT NULL DEFAULT -1,
		perk_navigation_id   INTEGER NOT NULL DEFAULT -1,
		perk_engineer_id     INTEGER NOT NULL DEFAULT -1,
		display_info         TEXT NOT NULL DEFAULT '',
		updated_at           TEXT NOT NULL DEFAULT (datetime('now')),
		PRIMARY KEY (user_id, loadout_id, slot)
	)`,
	// Admin dashboard (admin_metrics.go, admin_moderation.go): a load sample
	// every few minutes, every admin action, and the bans mmogbrain enforces
	// itself (a launcher JWT stays valid for 24 h, so the auth server's ban
	// alone would not stop a player who is already signed in).
	`CREATE TABLE IF NOT EXISTS admin_metrics_samples (
		ts        TEXT PRIMARY KEY,
		online    INTEGER NOT NULL DEFAULT 0,
		in_match  INTEGER NOT NULL DEFAULT 0,
		queued    INTEGER NOT NULL DEFAULT 0,
		instances INTEGER NOT NULL DEFAULT 0
	)`,
	`CREATE TABLE IF NOT EXISTS admin_audit (
		id         INTEGER PRIMARY KEY AUTOINCREMENT,
		created_at TEXT NOT NULL DEFAULT (datetime('now')),
		actor      TEXT NOT NULL DEFAULT '',
		action     TEXT NOT NULL,
		target     TEXT NOT NULL DEFAULT '',
		details    TEXT NOT NULL DEFAULT ''
	)`,
	`CREATE INDEX IF NOT EXISTS admin_audit_target ON admin_audit(target, id)`,
	`CREATE TABLE IF NOT EXISTS admin_bans (
		user_id    TEXT PRIMARY KEY,
		reason     TEXT NOT NULL DEFAULT '',
		created_at TEXT NOT NULL DEFAULT (datetime('now'))
	)`,
	// Daily contracts (daily_contracts.go). One row per contract ever
	// assigned; entry_id is the client's "eid" (YA_ContractReplace/Remove
	// name an assignment by it). state: active, completed (waiting for the
	// player to claim it; paid on the claim since 2026-11-01), acknowledged
	// (claimed), replaced
	// (rerolled), removed. Times are Unix seconds.
	`CREATE TABLE IF NOT EXISTS player_daily_contracts (
		entry_id     INTEGER PRIMARY KEY AUTOINCREMENT,
		user_id      TEXT NOT NULL,
		slot         INTEGER NOT NULL,
		quest_id     TEXT NOT NULL,
		difficulty   INTEGER NOT NULL DEFAULT 0,
		target       INTEGER NOT NULL,
		progress     INTEGER NOT NULL DEFAULT 0,
		reward       INTEGER NOT NULL DEFAULT 0,
		state        TEXT NOT NULL DEFAULT 'active',
		assigned_at  INTEGER NOT NULL,
		completed_at INTEGER NOT NULL DEFAULT 0
	)`,
	`CREATE INDEX IF NOT EXISTS player_daily_contracts_user ON player_daily_contracts(user_id, state)`,
	`CREATE TABLE IF NOT EXISTS player_contract_state (
		user_id          TEXT PRIMARY KEY,
		state_id         INTEGER NOT NULL DEFAULT 0,
		last_assignment  INTEGER NOT NULL DEFAULT 0,
		last_replace     INTEGER NOT NULL DEFAULT 0
	)`,
	// Server-wide flags (e.g. that the battle servers report per-kill detail).
	`CREATE TABLE IF NOT EXISTS server_flags (
		name  TEXT PRIMARY KEY,
		value TEXT NOT NULL DEFAULT ''
	)`,
	// Per-match figures for the Statistics screen that battle_results has no
	// column for (score, healing, double kills, first strikes, seconds per
	// ship class), one row per stat (match_statistics.go).
	`CREATE TABLE IF NOT EXISTS battle_result_stats (
		match_id TEXT NOT NULL,
		user_id  TEXT NOT NULL,
		stat     TEXT NOT NULL,
		value    INTEGER NOT NULL DEFAULT 0,
		PRIMARY KEY (match_id, user_id, stat)
	)`,
	// Run once: what the ribbons already recorded say about the matches played
	// before per-match stats were kept. First Strike's ribbon takes 1 event, so
	// it is exact; Domination's takes 2 (the double kill, Dominator VAL(2):T(15)),
	// so twice the ribbons is a lower bound (a match's odd one was dropped).
	`INSERT OR IGNORE INTO battle_result_stats(match_id,user_id,stat,value)
		SELECT 'before-2026-10-15', user_id,
			CASE ribbon_type WHEN 'FirstStrike' THEN 'first_strikes' ELSE 'double_kills' END,
			CASE ribbon_type WHEN 'FirstStrike' THEN count ELSE count*2 END
		FROM player_ribbons WHERE ribbon_type IN ('FirstStrike','Dominator') AND count > 0`,
	// Havoc runs (havoc.go): one row per player per run, reported by
	// battle-server-mod at Game Over (GET /battle/havoc). The score is the
	// team's total XP of the run, what the client's end-of-match screen
	// compares with the bests (YEOMHavocProgressionData m_teamTotalXP).
	`CREATE TABLE IF NOT EXISTS havoc_runs (
		match_id   TEXT NOT NULL,
		user_id    TEXT NOT NULL,
		score      INTEGER NOT NULL DEFAULT 0,
		waves      INTEGER NOT NULL DEFAULT 0,
		created_at TEXT NOT NULL DEFAULT (datetime('now')),
		PRIMARY KEY (match_id, user_id)
	)`,
	// The DN_HavocRewards_DT milestones a player was paid, per week: each one
	// pays once a week, the first time a run reaches it.
	`CREATE TABLE IF NOT EXISTS havoc_reward_claims (
		user_id    TEXT NOT NULL,
		week_start TEXT NOT NULL,
		reward     TEXT NOT NULL,
		match_id   TEXT NOT NULL DEFAULT '',
		created_at TEXT NOT NULL DEFAULT (datetime('now')),
		PRIMARY KEY (user_id, week_start, reward)
	)`,
	// Daily contracts pay when the player claims them in the contracts menu
	// (daily_contracts.go, 2026-11-01), no longer at the match that completes
	// them. paid marks a contract whose credits went out; every contract
	// completed before the change was paid with its match, so it must not
	// pay again when claimed.
	`ALTER TABLE player_daily_contracts ADD COLUMN paid INTEGER NOT NULL DEFAULT 0`,
	`UPDATE player_daily_contracts SET paid=1 WHERE completed_at>0`,
	// The GP a claim paid on top of the credits (contract_gp_reward,
	// economy_settings.go, 2026-11-07); 0 for every claim before it.
	`ALTER TABLE player_daily_contracts ADD COLUMN gp_paid INTEGER NOT NULL DEFAULT 0`,
	// An admin's review of a fair-play check result (fair_play_admin.go):
	// false_positive, watch or confirmed, with a note. A note only.
	`CREATE TABLE IF NOT EXISTS fair_play_reviews (
		match_id   TEXT NOT NULL,
		user_id    TEXT NOT NULL,
		status     TEXT NOT NULL,
		note       TEXT NOT NULL DEFAULT '',
		actor      TEXT NOT NULL DEFAULT '',
		updated_at TEXT NOT NULL DEFAULT (datetime('now')),
		PRIMARY KEY (match_id, user_id)
	)`,
	// When an admin last renamed the player (player_rename.go, Unix s): a
	// launcher token issued before it carries the old name.
	`ALTER TABLE player_state ADD COLUMN name_changed_at INTEGER NOT NULL DEFAULT 0`,
	// Market prices and sales set on the admin dashboard (market_pricing.go):
	// an override per price key (the code's value is the default), and sales
	// (times in Unix s) on top of the campaigns in market_campaigns.go.
	`CREATE TABLE IF NOT EXISTS market_price_overrides (
		key        TEXT PRIMARY KEY,
		amount     INTEGER NOT NULL,
		updated_at TEXT NOT NULL DEFAULT (datetime('now'))
	)`,
	`CREATE TABLE IF NOT EXISTS market_sales (
		id         INTEGER PRIMARY KEY AUTOINCREMENT,
		name       TEXT NOT NULL,
		percent    INTEGER NOT NULL,
		scope      TEXT NOT NULL,
		start_at   INTEGER NOT NULL,
		end_at     INTEGER NOT NULL,
		created_at TEXT NOT NULL DEFAULT (datetime('now'))
	)`,
	// Tech tree costs per node set on the admin dashboard (techtree_costs.go):
	// field "xp" (research) or "price" (credits; GP for a hero), amount NULL
	// = keep the code's value and only record its status and source.
	`CREATE TABLE IF NOT EXISTS techtree_cost_overrides (
		item_id    INTEGER NOT NULL,
		field      TEXT NOT NULL,
		amount     INTEGER,
		status     TEXT NOT NULL DEFAULT 'guess',
		source     TEXT NOT NULL DEFAULT '',
		updated_at TEXT NOT NULL DEFAULT (datetime('now')),
		PRIMARY KEY (item_id, field)
	)`,
	// The balancing editor (tune_editor.go): the working draft, one row per
	// changed field (value as JSON), and every published version with the
	// full set of its changes.
	`CREATE TABLE IF NOT EXISTS tune_draft (
		table_name TEXT NOT NULL,
		row_name   TEXT NOT NULL,
		field      TEXT NOT NULL,
		value      TEXT NOT NULL,
		updated_at TEXT NOT NULL DEFAULT (datetime('now')),
		PRIMARY KEY (table_name, row_name, field)
	)`,
	`CREATE TABLE IF NOT EXISTS tune_versions (
		id         INTEGER PRIMARY KEY AUTOINCREMENT,
		created_at TEXT NOT NULL DEFAULT (datetime('now')),
		actor      TEXT NOT NULL DEFAULT '',
		note       TEXT NOT NULL DEFAULT '',
		changes    TEXT NOT NULL
	)`,
	// The player's clock as their launcher reports it on Play
	// (player_clock.go): UTC offset in minutes and the Windows short-time
	// pattern, so Server chat lines carry the player's own local time.
	`CREATE TABLE IF NOT EXISTS player_clock (
		user_id    TEXT PRIMARY KEY,
		utc_offset INTEGER NOT NULL,
		pattern    TEXT NOT NULL DEFAULT '',
		am         TEXT NOT NULL DEFAULT '',
		pm         TEXT NOT NULL DEFAULT '',
		updated_at TEXT NOT NULL DEFAULT (datetime('now'))
	)`,
	// A balance stops at what the wire and the Go side hold: 2147483647
	// (int32). The columns are 64-bit and every earning is added in SQL
	// ("soft_currency = soft_currency + ?"), so nothing stopped a sum there;
	// the first value past int32 failed the Scan of the whole player_state
	// row, and the player was served a default account (player_state.go,
	// loadMmogPlayerState) -- at every login, until the row was repaired by
	// hand. Highest stored on 2026-11-10: free XP 705 million, credits and GP
	// 224 million, so nobody has been there. One trigger per statement kind;
	// SQLite does not re-fire a trigger from its own UPDATE
	// (recursive_triggers is off), and the WHEN is false afterwards anyway.
	`CREATE TRIGGER IF NOT EXISTS player_state_int32_update
	AFTER UPDATE OF soft_currency, premium_currency, free_xp, current_xp, rank_xp ON player_state
	WHEN NEW.soft_currency > 2147483647 OR NEW.premium_currency > 2147483647 OR NEW.free_xp > 2147483647
		OR NEW.current_xp > 2147483647 OR NEW.rank_xp > 2147483647
	BEGIN
		UPDATE player_state SET
			soft_currency = MIN(soft_currency, 2147483647),
			premium_currency = MIN(premium_currency, 2147483647),
			free_xp = MIN(free_xp, 2147483647),
			current_xp = MIN(current_xp, 2147483647),
			rank_xp = MIN(rank_xp, 2147483647)
		WHERE user_id = NEW.user_id;
	END`,
	`CREATE TRIGGER IF NOT EXISTS player_state_int32_insert
	AFTER INSERT ON player_state
	WHEN NEW.soft_currency > 2147483647 OR NEW.premium_currency > 2147483647 OR NEW.free_xp > 2147483647
		OR NEW.current_xp > 2147483647 OR NEW.rank_xp > 2147483647
	BEGIN
		UPDATE player_state SET
			soft_currency = MIN(soft_currency, 2147483647),
			premium_currency = MIN(premium_currency, 2147483647),
			free_xp = MIN(free_xp, 2147483647),
			current_xp = MIN(current_xp, 2147483647),
			rank_xp = MIN(rank_xp, 2147483647)
		WHERE user_id = NEW.user_id;
	END`,
	// The same for a ship's XP (highest stored 2026-11-10: 254,522).
	`CREATE TRIGGER IF NOT EXISTS player_ship_xp_int32_update
	AFTER UPDATE OF xp ON player_ship_xp
	WHEN NEW.xp > 2147483647
	BEGIN
		UPDATE player_ship_xp SET xp = 2147483647 WHERE user_id = NEW.user_id AND ship_id = NEW.ship_id;
	END`,
	`CREATE TRIGGER IF NOT EXISTS player_ship_xp_int32_insert
	AFTER INSERT ON player_ship_xp
	WHEN NEW.xp > 2147483647
	BEGIN
		UPDATE player_ship_xp SET xp = 2147483647 WHERE user_id = NEW.user_id AND ship_id = NEW.ship_id;
	END`,
	// Admin dashboard, 2026-11-12 (admin_moderation.go, admin_player_profile.go).
	// A ban may end by itself: expires_at is '' for a permanent ban, else the
	// UTC time "YYYY-MM-DD HH:MM:SS" (the format datetime('now') writes, so
	// the two compare as text).
	`ALTER TABLE admin_bans ADD COLUMN expires_at TEXT NOT NULL DEFAULT ''`,
	// A muted player stays online and can play; their chat lines are dropped.
	// expires_at as in admin_bans.
	`CREATE TABLE IF NOT EXISTS admin_chat_mutes (
		user_id    TEXT PRIMARY KEY,
		reason     TEXT NOT NULL DEFAULT '',
		created_at TEXT NOT NULL DEFAULT (datetime('now')),
		expires_at TEXT NOT NULL DEFAULT ''
	)`,
	// Free-text notes an admin keeps on an account (never shown to the player).
	`CREATE TABLE IF NOT EXISTS admin_player_notes (
		id         INTEGER PRIMARY KEY AUTOINCREMENT,
		user_id    TEXT NOT NULL,
		note       TEXT NOT NULL,
		actor      TEXT NOT NULL DEFAULT '',
		created_at TEXT NOT NULL DEFAULT (datetime('now'))
	)`,
	`CREATE INDEX IF NOT EXISTS admin_player_notes_user ON admin_player_notes(user_id, id)`,
	// APPEND ONLY from here on: migrations are numbered by their position
	// (see migrate), so an entry inserted higher up shifts every later one.
	// client_logs was first inserted after player_clock (2026-11-17) and ran
	// only because every shifted entry was a repeatable CREATE; moved here.
	// Game logs the launcher uploads after a session (client_logs.go). The
	// file itself is on disk (path, relative to the client-logs folder);
	// log_modified is the log's own time stamp, so a retried upload of the
	// same file is recognised.
	`CREATE TABLE IF NOT EXISTS client_logs (
		id               INTEGER PRIMARY KEY AUTOINCREMENT,
		user_id          TEXT NOT NULL,
		uploaded_at      TEXT NOT NULL DEFAULT (datetime('now')),
		log_modified     INTEGER NOT NULL DEFAULT 0,
		exit_code        INTEGER NOT NULL DEFAULT -1,
		crashed          INTEGER NOT NULL DEFAULT 0,
		seconds          INTEGER NOT NULL DEFAULT 0,
		late             INTEGER NOT NULL DEFAULT 0,
		launcher_version TEXT NOT NULL DEFAULT '',
		bytes            INTEGER NOT NULL DEFAULT 0,
		path             TEXT NOT NULL
	)`,
	`CREATE INDEX IF NOT EXISTS client_logs_user ON client_logs(user_id, id)`,
	// Custom room matches (custom_rooms.go): recorded and played like any
	// match, but they pay no rewards (battle_result.go).
	`ALTER TABLE matches ADD COLUMN custom INTEGER NOT NULL DEFAULT 0`,
	// Crash reports the launcher uploads (client_crashes.go): a zip of the
	// Windows Error Report the game queued, on disk (path, relative to the
	// crash-reports folder). report_name is the report's folder name, so a
	// report is stored once; report_time its folder's time stamp.
	`CREATE TABLE IF NOT EXISTS client_crashes (
		id               INTEGER PRIMARY KEY AUTOINCREMENT,
		user_id          TEXT NOT NULL,
		uploaded_at      TEXT NOT NULL DEFAULT (datetime('now')),
		report_name      TEXT NOT NULL,
		report_time      INTEGER NOT NULL DEFAULT 0,
		exit_code        INTEGER NOT NULL DEFAULT -1,
		on_exit          INTEGER NOT NULL DEFAULT 0,
		seconds          INTEGER NOT NULL DEFAULT 0,
		late             INTEGER NOT NULL DEFAULT 0,
		launcher_version TEXT NOT NULL DEFAULT '',
		files            INTEGER NOT NULL DEFAULT 0,
		bytes            INTEGER NOT NULL DEFAULT 0,
		path             TEXT NOT NULL
	)`,
	`CREATE UNIQUE INDEX IF NOT EXISTS client_crashes_report ON client_crashes(user_id, report_name)`,
	// How a player queues, set with the /pvp-only and /pvp chat commands
	// (queue_prefs.go; operator 2026-11-25). user_id undashed, lower case.
	// pvp_only 1: only players, no bots (a separate pool); 0: today's
	// matchmaking, bots fill the teams.
	`CREATE TABLE IF NOT EXISTS player_queue_prefs (
		user_id    TEXT PRIMARY KEY,
		pvp_only   INTEGER NOT NULL DEFAULT 0,
		updated_at TEXT NOT NULL DEFAULT (datetime('now'))
	)`,
	// A queue entry and a match in the PvP-only pool (matchmaker: grouped,
	// backfilled and hosted apart; the host gets DNTeamAI=00).
	`ALTER TABLE queue_entries ADD COLUMN pvp_only INTEGER NOT NULL DEFAULT 0`,
	`ALTER TABLE matches ADD COLUMN pvp_only INTEGER NOT NULL DEFAULT 0`,
	// Staff accounts (staff.go; operator 2026-11-25): a player account with
	// a role -- admin (everything), moderator, balancer -- for the dashboard
	// (own sign-in, limited pages) and the in-game "/" commands. user_id is
	// the 32-hex player id; added_by names who granted it.
	`CREATE TABLE IF NOT EXISTS staff (
		user_id    TEXT PRIMARY KEY,
		role       TEXT NOT NULL,
		added_by   TEXT NOT NULL DEFAULT '',
		created_at TEXT NOT NULL DEFAULT (datetime('now'))
	)`,
	// Dashboard sign-ins of staff accounts: the SHA-256 of the session token
	// (the token itself is only ever in the browser), its account and expiry.
	`CREATE TABLE IF NOT EXISTS staff_sessions (
		token_hash TEXT PRIMARY KEY,
		user_id    TEXT NOT NULL,
		created_at TEXT NOT NULL DEFAULT (datetime('now')),
		expires_at TEXT NOT NULL,
		ip         TEXT NOT NULL DEFAULT ''
	)`,
	`CREATE INDEX IF NOT EXISTS staff_sessions_user ON staff_sessions(user_id)`,
	// Staff two-factor sign-in (staff_totp.go): the RFC 6238 secret (base32;
	// '' = not set up yet, set up at the next sign-in) and the last time step
	// a code was accepted for, so a code works once.
	`ALTER TABLE staff ADD COLUMN totp_secret TEXT NOT NULL DEFAULT ''`,
	`ALTER TABLE staff ADD COLUMN totp_step INTEGER NOT NULL DEFAULT 0`,
	// Who was put into which match, kept after the slot goes (2026-12-09,
	// battle_member.go). A slot is deleted by the player's YA_LeaveMatchmaking,
	// which the client also sends on reaching the hangar, so a slot alone
	// cannot say whether a player joining a host belongs there: a reconnect
	// whose routine leave came first would look like a stranger. Filled by a
	// trigger on every slot insert (matchmaker, backfill, custom rooms alike),
	// and once from the slots there are now.
	`CREATE TABLE IF NOT EXISTS match_members (
		match_id TEXT NOT NULL,
		user_id  TEXT NOT NULL,
		added_at TEXT NOT NULL DEFAULT (datetime('now')),
		PRIMARY KEY (match_id, user_id)
	)`,
	`CREATE TRIGGER IF NOT EXISTS match_slots_member
	AFTER INSERT ON match_slots
	BEGIN
		INSERT OR IGNORE INTO match_members(match_id, user_id) VALUES (NEW.match_id, NEW.user_id);
	END`,
	`INSERT OR IGNORE INTO match_members(match_id, user_id) SELECT match_id, user_id FROM match_slots`,
	// The host's -MatchID is how a battle server names its match (/battle/*).
	`CREATE INDEX IF NOT EXISTS matches_battle_match_id ON matches(battle_match_id)`,
	// Per-player lookups on the results (2026-12-13): the dashboard's player
	// list ran four sub-queries per account over every result (17,418 rows,
	// key match_id first) -- 4.5 s for one page; with this index 0.017 s on
	// a copy. The profile, statistics and contracts read it by player too.
	`CREATE INDEX IF NOT EXISTS battle_results_user ON battle_results(user_id, created_at)`,
	// The same for the per-match figures (247,552 rows): the Statistics
	// screen (match_statistics.go) and the fair-play pages read them by player.
	`CREATE INDEX IF NOT EXISTS battle_result_stats_user ON battle_result_stats(user_id, stat)`,
	// When a player was last in the game (player_last_seen.go, 2026-12-22).
	`ALTER TABLE player_state ADD COLUMN last_seen TEXT NOT NULL DEFAULT ''`,
	// Filled from what is known: the latest of the account's creation, its last
	// login day, its last match result, and updated_at -- unless an admin action
	// on the account is what moved updated_at.
	`UPDATE player_state SET last_seen = MAX(created_at,
		CASE WHEN last_login_date<>'' THEN last_login_date||' 00:00:00' ELSE '' END,
		COALESCE((SELECT MAX(b.created_at) FROM battle_results b WHERE b.user_id=player_state.user_id), ''),
		CASE WHEN EXISTS (SELECT 1 FROM admin_audit a WHERE a.target=player_state.user_id
			AND a.created_at BETWEEN datetime(player_state.updated_at,'-3 seconds') AND datetime(player_state.updated_at,'+3 seconds'))
			THEN '' ELSE updated_at END)`,
	// Logs and crash reports of offline games, sent by hand
	// (client_logs_offline.go): kept apart from client_logs and client_crashes
	// so that nothing counting those sees them. path is relative to the
	// offline-logs folder.
	`CREATE TABLE IF NOT EXISTS client_offline_logs (
		id               INTEGER PRIMARY KEY AUTOINCREMENT,
		user_id          TEXT NOT NULL,
		uploaded_at      TEXT NOT NULL DEFAULT (datetime('now')),
		kind             TEXT NOT NULL,
		name             TEXT NOT NULL DEFAULT '',
		log_modified     INTEGER NOT NULL DEFAULT 0,
		seconds          INTEGER NOT NULL DEFAULT 0,
		launcher_version TEXT NOT NULL DEFAULT '',
		files            INTEGER NOT NULL DEFAULT 0,
		bytes            INTEGER NOT NULL DEFAULT 0,
		path             TEXT NOT NULL
	)`,
	`CREATE INDEX IF NOT EXISTS client_offline_logs_user ON client_offline_logs(user_id, id)`,
	// Remote match hosts (package remotehost, 2026-12-24). Host-supplied text is
	// bounded before it is stored.
	`CREATE TABLE IF NOT EXISTS match_hosts (
		id             TEXT PRIMARY KEY,
		pubkey         TEXT NOT NULL UNIQUE,
		owner          TEXT NOT NULL,
		owner_name     TEXT NOT NULL DEFAULT '',
		state          TEXT NOT NULL,
		paused_from    TEXT NOT NULL DEFAULT '',
		pause_reason   TEXT NOT NULL DEFAULT '',
		note           TEXT NOT NULL DEFAULT '',
		operator_run   INTEGER NOT NULL DEFAULT 0,
		max_matches    INTEGER NOT NULL DEFAULT 0,
		draining       INTEGER NOT NULL DEFAULT 0,
		info           TEXT NOT NULL DEFAULT '{}',
		approved_hw    TEXT NOT NULL DEFAULT '',
		approved_files TEXT NOT NULL DEFAULT '',
		approved_ip    TEXT NOT NULL DEFAULT '',
		ip             TEXT NOT NULL DEFAULT '',
		country        TEXT NOT NULL DEFAULT 'unknown',
		provider       TEXT NOT NULL DEFAULT 'unknown',
		rtt_ms         REAL NOT NULL DEFAULT 0,
		loss_pct       REAL NOT NULL DEFAULT 0,
		udp_ok         INTEGER NOT NULL DEFAULT 0,
		measured_at    TEXT NOT NULL DEFAULT '',
		changed        TEXT NOT NULL DEFAULT '',
		requested_at   TEXT NOT NULL,
		decided_at     TEXT NOT NULL DEFAULT '',
		decided_by     TEXT NOT NULL DEFAULT '',
		last_seen      TEXT NOT NULL DEFAULT ''
	)`,
	`CREATE TABLE IF NOT EXISTS match_host_orders (
		order_id        TEXT PRIMARY KEY,
		host_id         TEXT NOT NULL,
		battle_match_id TEXT NOT NULL,
		port            INTEGER NOT NULL,
		ready           INTEGER NOT NULL DEFAULT 0,
		created_at      TEXT NOT NULL,
		ended_at        TEXT NOT NULL DEFAULT ''
	)`,
	`CREATE INDEX IF NOT EXISTS match_host_orders_host ON match_host_orders(host_id, ended_at)`,
	// The id a player has in one remote match instead of the permanent one.
	`CREATE TABLE IF NOT EXISTS match_host_aliases (
		battle_match_id TEXT NOT NULL,
		user_id         TEXT NOT NULL,
		alias           TEXT NOT NULL UNIQUE,
		PRIMARY KEY (battle_match_id, user_id)
	)`,
	// What each result from a remote host paid, to be able to take it back.
	`CREATE TABLE IF NOT EXISTS match_host_payouts (
		id         INTEGER PRIMARY KEY AUTOINCREMENT,
		host_id    TEXT NOT NULL,
		match_id   TEXT NOT NULL,
		user_id    TEXT NOT NULL,
		kind       TEXT NOT NULL,
		credits    INTEGER NOT NULL DEFAULT 0,
		free_xp    INTEGER NOT NULL DEFAULT 0,
		current_xp INTEGER NOT NULL DEFAULT 0,
		ship_xp    TEXT NOT NULL DEFAULT '{}',
		ribbons    TEXT NOT NULL DEFAULT '{}',
		created_at TEXT NOT NULL DEFAULT (datetime('now')),
		undone_at  TEXT NOT NULL DEFAULT ''
	)`,
	`CREATE INDEX IF NOT EXISTS match_host_payouts_host ON match_host_payouts(host_id, created_at)`,
	// Results from remote hosts above the caps: not paid until released.
	`CREATE TABLE IF NOT EXISTS match_host_held (
		id         INTEGER PRIMARY KEY AUTOINCREMENT,
		host_id    TEXT NOT NULL,
		match_id   TEXT NOT NULL,
		user_id    TEXT NOT NULL,
		kind       TEXT NOT NULL,
		query      TEXT NOT NULL,
		reasons    TEXT NOT NULL,
		status     TEXT NOT NULL DEFAULT 'held',
		created_at TEXT NOT NULL DEFAULT (datetime('now')),
		decided_at TEXT NOT NULL DEFAULT '',
		decided_by TEXT NOT NULL DEFAULT '',
		UNIQUE (match_id, user_id, kind)
	)`,
	`ALTER TABLE matches ADD COLUMN host_id TEXT NOT NULL DEFAULT ''`,
	`ALTER TABLE matches ADD COLUMN host_trial INTEGER NOT NULL DEFAULT 0`,
	// The dashboard compares a host's payouts with the clients' reward records.
	`CREATE INDEX IF NOT EXISTS client_telemetry_battle ON client_telemetry(battle_id, user_id)`,
}

func Open(path string) (*sql.DB, error) {
	dsn := fmt.Sprintf("file:%s?_journal_mode=WAL&_foreign_keys=on&_busy_timeout=5000", path)
	database, err := sql.Open("sqlite3", dsn)
	if err != nil {
		return nil, fmt.Errorf("open sqlite: %w", err)
	}
	database.SetMaxOpenConns(1)
	if err := database.Ping(); err != nil {
		return nil, fmt.Errorf("ping sqlite: %w", err)
	}
	if err := migrate(database); err != nil {
		return nil, fmt.Errorf("migrate: %w", err)
	}
	return database, nil
}

func migrate(db *sql.DB) error {
	if _, err := db.Exec(`CREATE TABLE IF NOT EXISTS schema_versions (
		version INTEGER PRIMARY KEY,
		applied_at TEXT NOT NULL DEFAULT (datetime('now'))
	)`); err != nil {
		return err
	}
	var current int
	_ = db.QueryRow(`SELECT COALESCE(MAX(version),0) FROM schema_versions`).Scan(&current)

	// Migrations are keyed by INDEX, which makes the list's ORDER load-bearing:
	// editing it shifts every later version number. That has already bitten us
	// once -- this database recorded versions 1..23 while only 21 migrations
	// were declared, so player_stats_counters, sitting at index 11 after an
	// edit, was treated as long since applied and was never created. Its
	// absence surfaced only as a "mmog: read stats counters ... no such table"
	// warning, but playerStatsCounters() returns nothing on error, so every
	// career goal keyed on a counter silently read 0.
	//
	// So already-applied entries are re-run when, and only when, they are safe
	// to re-run: CREATE ... IF NOT EXISTS is, ALTER TABLE ... ADD COLUMN is
	// NOT. Re-running everything unconditionally looked tempting and took the
	// server down with "migration 20: duplicate column name: login_streak".
	for i, ddl := range migrations {
		v := i + 1
		if v <= current {
			if repeatableDDL(ddl) {
				if _, err := db.Exec(ddl); err != nil {
					return fmt.Errorf("re-apply migration %d: %w", v, err)
				}
			}
			continue
		}
		if _, err := db.Exec(ddl); err != nil {
			return fmt.Errorf("migration %d: %w", v, err)
		}
		if _, err := db.Exec(`INSERT INTO schema_versions(version) VALUES(?)`, v); err != nil {
			return fmt.Errorf("record schema version %d: %w", v, err)
		}
	}
	return nil
}

// repeatableDDL reports whether a migration can be executed again on a database
// that already has it. Only guarded CREATEs qualify; anything that mutates an
// existing table (ALTER TABLE ... ADD COLUMN) fails the second time.
func repeatableDDL(ddl string) bool {
	if strings.Contains(strings.ToUpper(ddl), "ALTER TABLE") {
		return false
	}
	return strings.Contains(strings.ToUpper(ddl), "IF NOT EXISTS")
}

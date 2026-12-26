package main

// Wiring of the remote match hosts (package remotehost) into mmogbrain.
//
// Environment (all optional):
//
//	DN_HOST_FILES_DIR          manifest.json and wer.dll for hosts, made by
//	                           scripts/make-host-files.sh (default: host-files
//	                           beside the database)
//	DN_HOSTS_DISCORD_WEBHOOK   where new requests are announced
//	DN_GEOIP_COUNTRY_CSV, DN_GEOIP_ASN_CSV   local address tables (geo.go)
//	DN_HOST_MIN_MATCH_SECONDS  earliest believable result (default 120)

import (
	"errors"
	"net/http"
	"net/url"
	"os"
	"path/filepath"
	"strings"
	"time"

	"github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/protocol"
	"github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/remotehost"
	"github.com/gorilla/mux"
	"github.com/sirupsen/logrus"
)

// remoteHosts is nil until setupRemoteHosts (tests that do not need it).
var remoteHosts *remotehost.Manager

func newRemoteHosts(secret []byte, filesDir string, log logrus.FieldLogger) *remotehost.Manager {
	return remotehost.New(remotehost.Config{
		DB:       currentMmogPlayerStateDB,
		FilesDir: filesDir,
		Authenticate: func(token string) (string, string, error) {
			// The owner's own sign-in token, verified as the game's login is.
			claims, err := protocol.VerifiedJWTClaims(token, secret, "launcher", "dreadnought")
			if err != nil {
				return "", "", err
			}
			pid := protocol.NormalizePlayerPID(protocol.GatewayClaimsUserID(claims))
			if pid == "" || adminPlayerBanned(pid) {
				return "", "", errors.New("account not accepted")
			}
			name := adminPlayerName(pid)
			if name == "" || name == "?" {
				name, _ = claims["username"].(string)
			}
			return pid, name, nil
		},
		Battle:   hostBattle,
		ClientIP: requestIP,
		Audit: func(action, target string, details any) {
			d, _ := details.(map[string]any)
			adminAuditSystemTarget(action, target, d)
		},
		Notify: remotehost.DiscordNotifier(os.Getenv("DN_HOSTS_DISCORD_WEBHOOK"), log),
		Geo:    remotehost.NewGeo(os.Getenv("DN_GEOIP_COUNTRY_CSV"), os.Getenv("DN_GEOIP_ASN_CSV")),
		Log:    log,
	})
}

func configureRemoteHosts(secret []byte, dbPath string, log logrus.FieldLogger) {
	dir := getenv("DN_HOST_FILES_DIR", filepath.Join(filepath.Dir(dbPath), "host-files"))
	remoteHosts = newRemoteHosts(secret, dir, log)
}

// serveRemoteHosts mounts the agent API and starts the housekeeping.
func serveRemoteHosts(r *mux.Router) {
	remoteHosts.Register(r)
	go func() {
		for range time.Tick(time.Minute) {
			remoteHosts.SweepNonces()
			if database := currentMmogPlayerStateDB(); database != nil {
				remotehost.ExpireRequests(database, time.Now())
			}
		}
	}()
}

// hostBattle answers a relayed /battle/ call (remotehost checked the host, its
// match and the player). Results go through the checks of host_results.go; the
// rest is what the local host gets.
func hostBattle(ref remotehost.OrderRef, path, rawQuery string) (int, string, []byte) {
	q, err := url.ParseQuery(rawQuery)
	if err != nil {
		return http.StatusBadRequest, "text/plain", []byte("bad request")
	}
	switch path {
	case "/battle/result":
		return remoteHostReport(ref.HostID, ref.BattleMatchID, "result", q)
	case "/battle/havoc":
		return remoteHostReport(ref.HostID, ref.BattleMatchID, "havoc", q)
	}
	handler := map[string]http.HandlerFunc{
		"/battle/botloadout": battleBotLoadoutHandler, "/battle/bots": battleBotsHandler,
		"/battle/loadout": battleLoadoutHandler, "/battle/player": battlePlayerHandler,
		"/battle/ribbons": battleRibbonsHandler, "/battle/scoring": battleScoringHandler,
		"/battle/tune": battleTuneHandler,
	}[path]
	if handler == nil {
		return http.StatusNotFound, "text/plain", []byte("not found")
	}
	// The handlers answer loopback callers only; this one is the server itself.
	req := &http.Request{Method: http.MethodGet, URL: &url.URL{Path: path, RawQuery: rawQuery}, Header: http.Header{}, RemoteAddr: "127.0.0.1:0"}
	w := newBufferedReply()
	handler(w, req)
	return w.status, w.header.Get("Content-Type"), w.body.Bytes()
}

// connectPlayerID is the id put into the travel address: on a remote host the
// player's id for that match, never the permanent one.
func connectPlayerID(matchID, pid string) string {
	database := currentMmogPlayerStateDB()
	if database == nil || matchID == "" {
		return pid
	}
	var hostID, battleMatchID string
	if err := database.QueryRow(`SELECT host_id, battle_match_id FROM matches WHERE id=?`, matchID).Scan(&hostID, &battleMatchID); err != nil || hostID == "" {
		return pid
	}
	if alias := remotehost.AliasFor(database, battleMatchID, pid); alias != "" {
		return alias
	}
	// No id for this player: the host is told nobody's.
	logrus.WithField("match", matchID).Warn("match hosts: a player has no id for this match")
	return strings.Repeat("0", 32)
}

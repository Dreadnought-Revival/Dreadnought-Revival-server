package agent

// The mod calls the main server's /battle/ routes over plain HTTP at
// DN_MMOG_HTTP. On a remote host that is this relay: one listener on loopback
// per match, only the allow-listed paths, only that match's id, sent on over
// the signed connection.

import (
	"context"
	"encoding/json"
	"fmt"
	"net"
	"net/http"
	"net/url"
	"strconv"
	"strings"
	"time"
)

// retryFor is how long a result that could not be delivered is tried again;
// retryEvery the pause between tries. The server pays a (match, player) once.
const (
	retryFor   = 10 * time.Minute
	retryEvery = 10 * time.Second
)

// forwarder sends one relayed call to the main server.
type forwarder func(ctx context.Context, req BattleRequest) (status int, body []byte, contentType string, err error)

func (c *Client) forwardBattle(ctx context.Context, req BattleRequest) (int, []byte, string, error) {
	raw, err := json.Marshal(req)
	if err != nil {
		return 0, nil, "", err
	}
	return c.send(ctx, http.MethodPost, APIPrefix+"battle", raw, nil)
}

// matchOK reports whether a call names this match (or a later round of it), or
// needs no match.
func matchOK(path string, q url.Values, matchID string) bool {
	switch path {
	case "/battle/bots", "/battle/ribbons", "/battle/scoring", "/battle/tune":
		return true
	}
	got := q.Get("match")
	if got == matchID {
		return true
	}
	round, ok := strings.CutPrefix(got, matchID+"-r")
	if !ok {
		return false
	}
	_, err := strconv.Atoi(round)
	return err == nil
}

type relay struct {
	addr string
	ln   net.Listener
	srv  *http.Server
}

func (r *relay) Close() {
	ctx, cancel := context.WithTimeout(context.Background(), 15*time.Second)
	defer cancel()
	_ = r.srv.Shutdown(ctx) // lets calls in flight finish
}

// startRelay serves one match's calls. send nil answers 404 to everything (the
// self-test match).
func startRelay(orderID, matchID string, send forwarder, logf func(string, ...any)) (*relay, error) {
	ln, err := net.Listen("tcp4", "127.0.0.1:0")
	if err != nil {
		return nil, err
	}
	handler := http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		path := r.URL.Path
		if send == nil || r.Method != http.MethodGet || !RelayPaths[path] || len(r.URL.RawQuery) > 8192 ||
			!matchOK(path, r.URL.Query(), matchID) {
			http.NotFound(w, r)
			return
		}
		req := BattleRequest{OrderID: orderID, Path: path, Query: r.URL.RawQuery}
		ctx, cancel := context.WithTimeout(context.Background(), 8*time.Second)
		defer cancel()
		status, body, ctype, err := send(ctx, req)
		if (err != nil || status >= 500) && (path == "/battle/result" || path == "/battle/havoc") {
			logf("relay: %s not delivered; trying again for %s", path, retryFor)
			go retry(req, send, logf)
		}
		if err != nil {
			http.Error(w, "main server not reachable", http.StatusBadGateway)
			return
		}
		if ctype != "" {
			w.Header().Set("Content-Type", ctype)
		}
		w.Header().Set("Content-Length", strconv.Itoa(len(body)))
		w.WriteHeader(status)
		_, _ = w.Write(body)
	})
	r := &relay{addr: ln.Addr().String(), ln: ln, srv: &http.Server{Handler: handler, ReadHeaderTimeout: 5 * time.Second, MaxHeaderBytes: 16 << 10}}
	go func() {
		if err := r.srv.Serve(ln); err != nil && err != http.ErrServerClosed {
			logf("relay: %v", fmt.Errorf("serve: %w", err))
		}
	}()
	return r, nil
}

func retry(req BattleRequest, send forwarder, logf func(string, ...any)) {
	deadline := time.Now().Add(retryFor)
	for time.Now().Before(deadline) {
		time.Sleep(retryEvery)
		ctx, cancel := context.WithTimeout(context.Background(), 15*time.Second)
		status, _, _, err := send(ctx, req)
		cancel()
		if err == nil && status < 500 {
			logf("relay: %s delivered late (server answered %d)", req.Path, status)
			return
		}
	}
	logf("relay: %s given up after %s", req.Path, retryFor)
}

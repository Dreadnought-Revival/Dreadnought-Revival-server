package middleware

import (
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"net/http/httputil"
	"net/url"
	"testing"
	"time"
)

func limited(limit int) http.Handler {
	return NewRateLimiter(limit, time.Minute).Middleware(http.HandlerFunc(func(w http.ResponseWriter, _ *http.Request) {
		w.WriteHeader(http.StatusOK)
	}))
}

// behindGateway is the service behind a reverse proxy on this machine, set up
// as gateway/main.go does it. send makes one request as the player at addr.
func behindGateway(t *testing.T, service http.Handler) (send func(addr, forged string) int) {
	t.Helper()
	backend := httptest.NewServer(service)
	t.Cleanup(backend.Close)
	upstream, err := url.Parse(backend.URL)
	if err != nil {
		t.Fatal(err)
	}
	proxy := httputil.NewSingleHostReverseProxy(upstream)
	proxy.Director = func(req *http.Request) {
		req.URL.Scheme, req.URL.Host, req.Host = upstream.Scheme, upstream.Host, upstream.Host
	}
	return func(addr, forged string) int {
		req := httptest.NewRequest(http.MethodPost, "/auth/", nil)
		req.RemoteAddr = addr
		if forged != "" {
			req.Header.Set("X-Forwarded-For", forged)
		}
		rec := httptest.NewRecorder()
		proxy.ServeHTTP(rec, req)
		return rec.Code
	}
}

// Every player came in from the gateway's loopback address, so one of them
// pressing Sign in too often locked out all the others (2026-12-27).
func TestPlayersBehindTheGatewayHaveTheirOwnLimit(t *testing.T) {
	send := behindGateway(t, limited(2))
	for i := 0; i < 3; i++ {
		send("198.51.100.1:5000", "")
	}
	if got := send("198.51.100.1:5001", ""); got != http.StatusTooManyRequests {
		t.Errorf("the player over the limit: %d, want 429", got)
	}
	if got := send("198.51.100.2:5000", ""); got != http.StatusOK {
		t.Errorf("another player: %d, want 200", got)
	}
}

// The player's own X-Forwarded-For must not buy a fresh limit.
func TestForgedForwardedForDoesNotResetTheLimit(t *testing.T) {
	send := behindGateway(t, limited(2))
	forged := []string{"203.0.113.1", "203.0.113.2", "203.0.113.3, 203.0.113.4"}
	var last int
	for _, f := range forged {
		last = send("198.51.100.1:5000", f)
	}
	if last != http.StatusTooManyRequests {
		t.Errorf("third request with changing headers: %d, want 429", last)
	}
}

// From anywhere but this machine the header is ignored.
func TestForwardedForIgnoredFromOtherPeers(t *testing.T) {
	h := limited(2)
	var last int
	for _, f := range []string{"203.0.113.1", "203.0.113.2", "203.0.113.3"} {
		req := httptest.NewRequest(http.MethodPost, "/auth/", nil)
		req.RemoteAddr = "198.51.100.9:5000"
		req.Header.Set("X-Forwarded-For", f)
		rec := httptest.NewRecorder()
		h.ServeHTTP(rec, req)
		last = rec.Code
	}
	if last != http.StatusTooManyRequests {
		t.Errorf("third request: %d, want 429", last)
	}
}

// The launcher shows error.message; a plain string there hid the reason.
func TestRateLimitReplyIsReadable(t *testing.T) {
	h := limited(0)
	rec := httptest.NewRecorder()
	h.ServeHTTP(rec, httptest.NewRequest(http.MethodPost, "/auth/", nil))
	var body struct {
		Error struct {
			Message string `json:"message"`
		} `json:"error"`
		Message string `json:"message"`
	}
	if err := json.Unmarshal(rec.Body.Bytes(), &body); err != nil || body.Error.Message == "" {
		t.Errorf("reply %s: %v", rec.Body.String(), err)
	}
}

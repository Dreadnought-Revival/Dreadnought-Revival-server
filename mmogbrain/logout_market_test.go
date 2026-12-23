package main

import (
	"io"
	"net/http"
	"net/http/httptest"
	"testing"
	"time"

	"github.com/sirupsen/logrus"
)

// A logout the server accepts makes the client's MarketManager drop its
// subscribers, and the next login's market then reaches nobody (handleGWLogout).
// So a session that never got its item catalog is refused, and one that did is
// logged out as before.
func TestLogoutBeforeTheMarketKeepsTheClientSubscribed(t *testing.T) {
	const sessionID = "00000000-0000-4000-8000-00000000a0a0"
	sessionsMu.Lock()
	sessions[sessionID] = gatewaySession{UserID: "logout-market-test", Username: "tester", createdAt: time.Now()}
	sessionsMu.Unlock()
	t.Cleanup(func() {
		sessionsMu.Lock()
		delete(sessions, sessionID)
		sessionsMu.Unlock()
	})

	call := func(path string, handler http.HandlerFunc) int {
		t.Helper()
		req := httptest.NewRequest(http.MethodPost, path, nil)
		req.Header.Set("Authorization", "Session "+sessionID+", tester")
		rec := httptest.NewRecorder()
		handler(rec, req)
		return rec.Code
	}
	log := logrus.New()
	log.SetOutput(io.Discard)
	logout := makeGatewayHandler(log, nil, handleGWLogout)
	catalog := makeGatewayHandler(log, nil, handleGWCatalog)

	if code := call("/api/v1/authentication/logout", logout); code != http.StatusNotFound {
		t.Fatalf("logout before any catalog: status %d, want 404", code)
	}
	// The other catalogs alone do not make a market.
	call("/api/v1/catalog/currency_pack_vc", catalog)
	if code := call("/api/v1/authentication/logout", logout); code != http.StatusNotFound {
		t.Fatalf("logout before the item catalog: status %d, want 404", code)
	}
	if code := call("/api/v1/catalog/digital_items_vc", catalog); code != http.StatusOK {
		t.Fatalf("item catalog: status %d", code)
	}
	if code := call("/api/v1/authentication/logout", logout); code != http.StatusOK {
		t.Fatalf("logout after the item catalog: status %d, want 200", code)
	}
}

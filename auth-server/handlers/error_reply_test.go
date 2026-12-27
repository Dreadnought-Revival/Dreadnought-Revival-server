package handlers

import (
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"
)

// launcherMessage reads an error reply the way the released launcher does
// (serverMessage in Dreadnought-Revival-Launcher account.go): one struct, and
// any type mismatch throws the whole body away.
func launcherMessage(t *testing.T, payload []byte) string {
	t.Helper()
	var body struct {
		Error struct {
			Message string `json:"message"`
		} `json:"error"`
		Message string `json:"message"`
	}
	if err := json.Unmarshal(payload, &body); err != nil {
		t.Errorf("the launcher cannot read %s: %v", payload, err)
		return ""
	}
	if body.Error.Message != "" {
		return body.Error.Message
	}
	return body.Message
}

// A player who forgot the password on a server without SMTP saw "the server
// answered HTTP 503" instead of being sent to a moderator (2026-12-27).
func TestLauncherShowsWhyResetIsOff(t *testing.T) {
	h := newTestHandler(t)
	for name, handler := range map[string]http.HandlerFunc{"forgot": h.ForgotPassword, "reset": h.ResetPassword} {
		rec := httptest.NewRecorder()
		handler(rec, httptest.NewRequest(http.MethodPost, "/auth/password/"+name,
			strings.NewReader(`{"email":"pilot@example.com"}`)))
		if rec.Code != http.StatusServiceUnavailable {
			t.Fatalf("%s: %d, want 503", name, rec.Code)
		}
		if got := launcherMessage(t, rec.Body.Bytes()); !strings.Contains(got, "moderator") {
			t.Errorf("%s: the launcher shows %q", name, got)
		}
	}
}

// An unknown name and a wrong password get the same answer, which names the
// mistakes players made.
func TestSignInRefusalIsReadableAndTheSame(t *testing.T) {
	h := newTestHandler(t)
	register(t, h, "StarPilot", "pilot@example.com", "hunter2x")
	var shown []string
	for _, attempt := range [][2]string{{"StarPilott", "hunter2x"}, {"StarPilot", "wrong-password"}} {
		rec := passwordLogin(t, h, attempt[0], attempt[1])
		if rec.Code != http.StatusUnauthorized {
			t.Fatalf("%s: %d, want 401", attempt[0], rec.Code)
		}
		shown = append(shown, launcherMessage(t, rec.Body.Bytes()))
	}
	if shown[0] != shown[1] {
		t.Errorf("unknown name and wrong password are told apart: %q / %q", shown[0], shown[1])
	}
	for _, want := range []string{"spelling", "email", "account"} {
		if !strings.Contains(shown[0], want) {
			t.Errorf("message %q does not mention %q", shown[0], want)
		}
	}
}

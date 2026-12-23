package main

import (
	"encoding/json"
	"go/ast"
	"go/parser"
	"go/token"
	"io/fs"
	"net/http"
	"net/http/httptest"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"github.com/golang-jwt/jwt/v5"
	"github.com/gorilla/mux"
	"github.com/sirupsen/logrus"

	"github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/handlers"
	"github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/protocol"
	"github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/savefile"
)

const (
	saveTestAlice = "1111111111111111111111111111aaaa"
	saveTestBob   = "2222222222222222222222222222bbbb"
)

// saveToken is a player token as auth-server signs it for the launcher.
func saveToken(t *testing.T, secret []byte, userID string) string {
	t.Helper()
	s, err := jwt.NewWithClaims(jwt.SigningMethodHS256, jwt.MapClaims{"user_id": userID, "aud": "launcher", "realm": "dreadnought.pc-us",
		"iss": protocol.GatewayJWTIssuer, "exp": time.Now().Add(time.Hour).Unix()}).SignedString(secret)
	if err != nil {
		t.Fatal(err)
	}
	return s
}

func saveTestRouter(t *testing.T) (*mux.Router, []byte) {
	t.Helper()
	secret := []byte("test-secret")
	old := mmogJWTSecret()
	setMmogJWTSecret(secret)
	saveExports = &saveExportLimiter{buckets: map[string]*saveExportBucket{}}
	resetAdminModeration(t)
	t.Cleanup(func() { setMmogJWTSecret(old) })
	log := logrus.New()
	log.SetLevel(logrus.PanicLevel)
	return newRouter(&handlers.Handler{Log: log}, secret, "admin-key", "internal-key", log), secret
}

func saveRequest(r http.Handler, method, path, bearer, body string) *httptest.ResponseRecorder {
	req := httptest.NewRequest(method, path, strings.NewReader(body))
	if bearer != "" {
		req.Header.Set("Authorization", "Bearer "+bearer)
	}
	w := httptest.NewRecorder()
	r.ServeHTTP(w, req)
	return w
}

func TestSaveDownloadIsTheCallersOwn(t *testing.T) {
	database := useTempMmogPlayerStateDB(t)
	router, secret := saveTestRouter(t)
	for pid, name := range map[string]string{saveTestAlice: "Alice", saveTestBob: "Bob"} {
		if _, err := database.Exec(`INSERT INTO player_state(user_id,display_name) VALUES(?,?)`, pid, name); err != nil {
			t.Fatal(err)
		}
	}
	token := saveToken(t, secret, saveTestAlice)

	if w := saveRequest(router, "GET", "/launcher/save", "", ""); w.Code != http.StatusUnauthorized {
		t.Fatalf("without a token: %d", w.Code)
	}
	if w := saveRequest(router, "GET", "/launcher/save", saveToken(t, []byte("another secret"), saveTestAlice), ""); w.Code != http.StatusUnauthorized {
		t.Fatalf("with a forged token: %d", w.Code)
	}
	// Another player's id anywhere else in the request is not read.
	w := saveRequest(router, "GET", "/launcher/save?user="+saveTestBob+"&user_id="+saveTestBob, token, `{"user_id":"`+saveTestBob+`"}`)
	if w.Code != http.StatusOK {
		t.Fatalf("own save: %d %s", w.Code, w.Body)
	}
	var got savefile.File
	if err := json.Unmarshal(w.Body.Bytes(), &got); err != nil {
		t.Fatal(err)
	}
	if got.Format != savefile.Format || got.Version != savefile.Version {
		t.Fatalf("format %q %d", got.Format, got.Version)
	}
	if body := w.Body.String(); !strings.Contains(body, "Alice") || strings.Contains(body, "Bob") {
		t.Fatalf("not the caller's save: %s", body)
	}
	if w := saveRequest(router, "GET", "/launcher/save", saveToken(t, secret, "33333333333333333333333333333333"), ""); w.Code != http.StatusNotFound {
		t.Fatalf("an account that never played: %d", w.Code)
	}
}

func TestSaveDownloadRefusesBannedAndRepeats(t *testing.T) {
	database := useTempMmogPlayerStateDB(t)
	router, secret := saveTestRouter(t)
	for _, pid := range []string{saveTestAlice, saveTestBob} {
		if _, err := database.Exec(`INSERT INTO player_state(user_id) VALUES(?)`, pid); err != nil {
			t.Fatal(err)
		}
	}
	if _, err := database.Exec(`INSERT INTO admin_bans(user_id,reason,expires_at) VALUES(?,'test','')`, saveTestBob); err != nil {
		t.Fatal(err)
	}
	if w := saveRequest(router, "GET", "/launcher/save", saveToken(t, secret, saveTestBob), ""); w.Code != http.StatusForbidden {
		t.Fatalf("banned: %d", w.Code)
	}
	token := saveToken(t, secret, saveTestAlice)
	for i := 0; i < saveExportBurst; i++ {
		if w := saveRequest(router, "GET", "/launcher/save", token, ""); w.Code != http.StatusOK {
			t.Fatalf("request %d: %d", i+1, w.Code)
		}
	}
	w := saveRequest(router, "GET", "/launcher/save", token, "")
	if w.Code != http.StatusTooManyRequests || w.Header().Get("Retry-After") == "" {
		t.Fatalf("after the burst: %d, Retry-After %q", w.Code, w.Header().Get("Retry-After"))
	}
}

func TestSaveExportLimiterRefills(t *testing.T) {
	l := &saveExportLimiter{buckets: map[string]*saveExportBucket{}}
	now := time.Unix(1000000, 0)
	for i := 0; i < saveExportBurst; i++ {
		if !l.allow("p", now) {
			t.Fatal("burst")
		}
	}
	if l.allow("p", now.Add(saveExportRefill-time.Second)) {
		t.Fatal("refilled early")
	}
	if !l.allow("p", now.Add(saveExportRefill)) || l.allow("p", now.Add(saveExportRefill)) {
		t.Fatal("one token after one period")
	}
}

// The server must never get anything that accepts a save. A save sent to every
// route with every method changes nothing, and the save's own route only
// answers GET.
func TestNoEndpointAcceptsASave(t *testing.T) {
	database := useTempMmogPlayerStateDB(t)
	router, secret := saveTestRouter(t)
	if err := seedMmogPlayerState(database, saveTestAlice); err != nil {
		t.Fatal(err)
	}
	snapshot := func() string {
		save, err := savefile.Export(t.Context(), database, saveTestAlice)
		if err != nil {
			t.Fatal(err)
		}
		save.ExportedAt = ""
		raw, err := json.Marshal(save)
		if err != nil {
			t.Fatal(err)
		}
		return string(raw)
	}
	before := snapshot()
	// The same save with richer numbers: what a cheater would send back.
	var forged savefile.File
	if err := json.Unmarshal([]byte(before), &forged); err != nil {
		t.Fatal(err)
	}
	state := forged.Data["player_state"]
	for i := range state.Columns[:6] {
		state.Rows[0][i] = 999999
	}
	body, _ := json.Marshal(forged)
	token := saveToken(t, secret, saveTestAlice)

	var paths []string
	if err := router.Walk(func(route *mux.Route, _ *mux.Router, _ []*mux.Route) error {
		if path, err := route.GetPathTemplate(); err == nil {
			paths = append(paths, strings.NewReplacer("{id}", "x", "{file}", "x").Replace(path))
		}
		return nil
	}); err != nil {
		t.Fatal(err)
	}
	if len(paths) < 20 {
		t.Fatalf("only %d routes found", len(paths))
	}
	for _, path := range paths {
		for _, method := range []string{"POST", "PUT", "PATCH", "DELETE"} {
			func() {
				// Handlers without their services here may panic; they have
				// then not stored anything, which the snapshot checks.
				defer func() { _ = recover() }()
				w := saveRequest(router, method, path, token, string(body))
				if strings.Contains(path, "save") && w.Code < 400 {
					t.Errorf("%s %s answered %d", method, path, w.Code)
				}
			}()
		}
	}
	if after := snapshot(); after != before {
		t.Fatalf("a request with a save in it changed the player:\n%s\n%s", before, after)
	}
}

// Only the export half of savefile is used by the server: no file outside the
// offline supervisor refers to anything else in it.
func TestServerHasNoSaveImporter(t *testing.T) {
	allowed := map[string]bool{"Export": true, "ErrNoPlayer": true}
	err := filepath.WalkDir(".", func(path string, d fs.DirEntry, err error) error {
		if err != nil {
			return err
		}
		if d.IsDir() {
			if path == "cmd" || path == "savefile" {
				return filepath.SkipDir
			}
			return nil
		}
		if !strings.HasSuffix(path, ".go") || strings.HasSuffix(path, "_test.go") {
			return nil
		}
		file, err := parser.ParseFile(token.NewFileSet(), path, nil, 0)
		if err != nil {
			return err
		}
		ast.Inspect(file, func(n ast.Node) bool {
			if sel, ok := n.(*ast.SelectorExpr); ok {
				if x, ok := sel.X.(*ast.Ident); ok && x.Name == "savefile" && !allowed[sel.Sel.Name] {
					t.Errorf("%s uses savefile.%s: the server only writes saves", path, sel.Sel.Name)
				}
			}
			return true
		})
		return nil
	})
	if err != nil {
		t.Fatal(err)
	}
}

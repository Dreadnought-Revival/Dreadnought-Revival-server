package main

// A profile is one local database and the player id in it.
//
//   - "local": a new player with the normal starter state (mmogbrain seeds it
//     at first sign-in).
//   - "synced-<file>": a copy of the player's server save (-save), imported
//     again whenever the copy changes. Progress made offline stays until a
//     newer copy arrives, and none of it ever goes to the server.

import (
	"bytes"
	"crypto/sha256"
	"database/sql"
	"encoding/base64"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strings"
	"unicode"

	"github.com/google/uuid"

	mmogdb "github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/db"
	"github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/savefile"
)

const defaultCaptain = "Captain"

type profile struct {
	Name     string `json:"-"` // "local" or "synced-..."
	DB       string `json:"-"`
	PlayerID string `json:"player_id"` // UUID, as auth-server writes them
	Username string `json:"username"`
	// The copy a synced profile was made from.
	Source   string `json:"source_sha256,omitempty"`
	SaveDate string `json:"save_date,omitempty"`
}

// captainName makes a usable captain name: no '#' (it starts the number the
// server appends), no control characters, at most 32.
func captainName(s string) string {
	s = strings.TrimSpace(strings.Map(func(r rune) rune {
		if r == '#' || !unicode.IsPrint(r) {
			return -1
		}
		return r
	}, s))
	if r := []rune(s); len(r) > 32 {
		s = strings.TrimSpace(string(r[:32]))
	}
	return s
}

func profileFiles(data, name string) (db, meta string) {
	base := filepath.Join(data, "profiles", name)
	return base + ".db", base + ".json"
}

func readProfile(data, name string) (profile, bool) {
	db, meta := profileFiles(data, name)
	p := profile{Name: name, DB: db}
	raw, err := os.ReadFile(meta)
	if err != nil || json.Unmarshal(raw, &p) != nil {
		return p, false
	}
	if _, err := uuid.Parse(p.PlayerID); err != nil {
		return p, false
	}
	return p, true
}

func writeProfile(data string, p profile) error {
	_, meta := profileFiles(data, p.Name)
	raw, err := json.Marshal(p)
	if err != nil {
		return err
	}
	return os.WriteFile(meta, raw, 0o600)
}

func removeDB(path string) error {
	for _, f := range []string{path, path + "-wal", path + "-shm"} {
		if err := os.Remove(f); err != nil && !errors.Is(err, os.ErrNotExist) {
			return err
		}
	}
	return nil
}

func removeLocalProfile(data string) error {
	db, meta := profileFiles(data, "local")
	if err := os.Remove(meta); err != nil && !errors.Is(err, os.ErrNotExist) {
		return err
	}
	return removeDB(db)
}

// endOldMatches clears what belonged to the last run's battle server, which is
// gone: the queue and any match still open. The matchmaker would end such a
// match itself, but only at its first look, and a sign-in before that is sent
// to the dead address.
func endOldMatches(path string) error {
	database, err := mmogdb.Open(path)
	if err != nil {
		return err
	}
	defer func() { _ = database.Close() }()
	for _, q := range []string{
		`DELETE FROM queue_entries`,
		`DELETE FROM match_slots`,
		`DELETE FROM match_members`,
		`UPDATE matches SET status='ended', ended_at=datetime('now') WHERE status!='ended'`,
	} {
		if _, err := database.Exec(q); err != nil {
			return fmt.Errorf("%s: %w", q, err)
		}
	}
	return nil
}

// openProfile returns the profile to play: the local one, or the copy of
// savePath.
func openProfile(data, savePath, name string) (profile, error) {
	if err := os.MkdirAll(filepath.Join(data, "profiles"), 0o700); err != nil {
		return profile{}, err
	}
	if savePath == "" {
		p, ok := readProfile(data, "local")
		if ok {
			return p, nil
		}
		// A database without its id is of no use; start clean.
		if err := removeDB(p.DB); err != nil {
			return p, err
		}
		p.PlayerID, p.Username = uuid.NewString(), captainName(name)
		if p.Username == "" {
			p.Username = defaultCaptain
		}
		return p, writeProfile(data, p)
	}

	raw, err := readLimited(savePath, savefile.MaxBytes)
	if err != nil {
		return profile{}, fmt.Errorf("read the save copy: %w", err)
	}
	sum := sha256.Sum256(raw)
	source := hex.EncodeToString(sum[:])
	key := strings.Map(func(r rune) rune {
		if r < 128 && (unicode.IsLetter(r) || unicode.IsDigit(r) || r == '-' || r == '.' || r == '_') {
			return r
		}
		return '_'
	}, strings.TrimSuffix(filepath.Base(savePath), filepath.Ext(savePath)))
	p, ok := readProfile(data, "synced-"+key)
	if _, err := os.Stat(p.DB); ok && err == nil && p.Source == source {
		return p, nil
	}
	save, err := parseSave(raw)
	if err != nil {
		return p, err
	}
	if !ok {
		p.PlayerID = uuid.NewString()
	}
	p.Source, p.SaveDate = source, save.ExportedAt
	p.Username = captainName(saveDisplayName(save))
	if p.Username == "" || p.Username == "Local" {
		p.Username = captainName(name)
	}
	if p.Username == "" {
		p.Username = defaultCaptain
	}
	if err := importSave(p.DB, p.PlayerID, save); err != nil {
		return p, fmt.Errorf("import the save copy: %w", err)
	}
	return p, writeProfile(data, p)
}

func readLimited(path string, limit int64) ([]byte, error) {
	f, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	defer func() { _ = f.Close() }()
	raw, err := io.ReadAll(io.LimitReader(f, limit+1))
	if err != nil {
		return nil, err
	}
	if int64(len(raw)) > limit {
		return nil, fmt.Errorf("larger than %d bytes", limit)
	}
	return raw, nil
}

func parseSave(raw []byte) (*savefile.File, error) {
	var f savefile.File
	d := json.NewDecoder(bytes.NewReader(raw))
	d.UseNumber() // ids are integers; keep them exact
	if err := d.Decode(&f); err != nil {
		return nil, fmt.Errorf("the save copy is damaged: %w", err)
	}
	if f.Format != savefile.Format {
		return nil, errors.New("this is not a save copy")
	}
	if f.Version != savefile.Version {
		return nil, fmt.Errorf("the save copy has version %d, this offline package reads %d: update the offline package", f.Version, savefile.Version)
	}
	return &f, nil
}

func saveDisplayName(f *savefile.File) string {
	rows := f.Data["player_state"]
	for i, c := range rows.Columns {
		if c == "display_name" && len(rows.Rows) == 1 && i < len(rows.Rows[0]) {
			s, _ := rows.Rows[0][i].(string)
			return s
		}
	}
	return ""
}

// importSave writes the save into a new database at path for playerID. The
// file is data only: table and column names come from savefile.Tables, never
// from the file.
func importSave(path, playerID string, f *savefile.File) (err error) {
	pid := strings.ToLower(strings.ReplaceAll(playerID, "-", ""))
	tmp := path + ".new"
	if err := removeDB(tmp); err != nil {
		return err
	}
	defer func() { _ = removeDB(tmp) }()
	database, err := mmogdb.Open(tmp)
	if err != nil {
		return err
	}
	err = importRows(database, pid, f)
	if cerr := database.Close(); err == nil {
		err = cerr
	}
	if err != nil {
		return err
	}
	if err := removeDB(path); err != nil {
		return err
	}
	return os.Rename(tmp, path)
}

func importRows(database *sql.DB, pid string, f *savefile.File) error {
	tx, err := database.Begin()
	if err != nil {
		return err
	}
	defer func() { _ = tx.Rollback() }()
	for _, t := range savefile.Tables {
		rows, ok := f.Data[t.Name]
		if !ok {
			continue
		}
		// The columns both this program and the file know.
		var columns []string
		var from []int
		for i, c := range rows.Columns {
			for _, known := range t.Columns {
				if c == known {
					columns, from = append(columns, known), append(from, i)
					break
				}
			}
		}
		if len(columns) == 0 {
			continue
		}
		query := `INSERT OR REPLACE INTO ` + t.Name + ` (user_id,` + strings.Join(columns, ",") + `) VALUES(?` + strings.Repeat(",?", len(columns)) + `)`
		for n, row := range rows.Rows {
			if len(row) != len(rows.Columns) {
				return fmt.Errorf("%s row %d is damaged", t.Name, n)
			}
			values := []any{pid}
			for i, c := range columns {
				v, err := sqlValue(row[from[i]], t.IsBlob(c))
				if err != nil {
					return fmt.Errorf("%s.%s row %d: %w", t.Name, c, n, err)
				}
				values = append(values, v)
			}
			if _, err := tx.Exec(query, values...); err != nil {
				return fmt.Errorf("%s row %d: %w", t.Name, n, err)
			}
		}
	}
	return tx.Commit()
}

func sqlValue(v any, blob bool) (any, error) {
	switch x := v.(type) {
	case nil:
		return nil, nil
	case string:
		if blob {
			return base64.StdEncoding.DecodeString(x)
		}
		return x, nil
	case json.Number:
		if i, err := x.Int64(); err == nil {
			return i, nil
		}
		return x.Float64()
	}
	return nil, fmt.Errorf("unexpected value %T", v)
}

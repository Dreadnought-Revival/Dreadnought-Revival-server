package agent

// The game file list: path, size and SHA-256 of every file a host needs, made
// from the operator's files (never the files themselves), and the same check on
// a host.

import (
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"io"
	"io/fs"
	"os"
	"path/filepath"
	"sort"
	"strings"
)

// binaryDir is where the game exe and wer.dll are, inside the game folder.
const binaryDir = "DreadGame/Binaries/Win64"

const exeName = "DreadGame-Win64-Shipping.exe"

// GameRoot finds the game folder (the one holding DreadGame/Binaries/Win64)
// from what the owner typed: that folder, a folder above it, or the exe.
func GameRoot(dir string) (string, error) {
	abs, err := filepath.Abs(dir)
	if err != nil {
		return "", err
	}
	if filepath.Base(abs) == exeName {
		abs = filepath.Dir(filepath.Dir(filepath.Dir(filepath.Dir(abs))))
	}
	for _, sub := range []string{"", "DreadGame", "Dreadnought/DreadGame"} {
		root := filepath.Join(abs, filepath.FromSlash(sub))
		if st, err := os.Stat(filepath.Join(root, filepath.FromSlash(binaryDir), exeName)); err == nil && st.Mode().IsRegular() {
			return root, nil
		}
	}
	return "", fmt.Errorf("no %s/%s under %s", binaryDir, exeName, abs)
}

// skipFile is a file that is not part of the game: saves, logs, dumps,
// backups, mod files and other copies of the exe.
func skipFile(rel string) bool {
	parts := strings.Split(rel, "/")
	for _, p := range parts[:len(parts)-1] {
		if strings.EqualFold(p, "Saved") {
			return true
		}
	}
	base := strings.ToLower(parts[len(parts)-1])
	switch {
	case strings.HasSuffix(base, ".log"), strings.HasSuffix(base, ".dmp"), strings.Contains(base, ".bak"):
		return true
	case base == "wer.dll", strings.HasPrefix(base, "dn_"), strings.HasPrefix(base, "dn-"):
		return true
	case strings.HasPrefix(base, "dreadgame-win64-shipping-"):
		return true
	}
	return false
}

// hashCache keeps hashes by size and time stamp, so a restart does not read
// gigabytes again. "doctor" clears it.
type hashCache struct {
	path    string
	Entries map[string]cacheEntry `json:"entries"`
}

type cacheEntry struct {
	Size  int64  `json:"size"`
	Time  int64  `json:"time"`
	Inode uint64 `json:"inode,omitempty"`
	SHA   string `json:"sha"`
}

func openHashCache(path string) *hashCache {
	c := &hashCache{path: path}
	if raw, err := os.ReadFile(path); err == nil {
		_ = json.Unmarshal(raw, c)
	}
	if c.Entries == nil {
		c.Entries = map[string]cacheEntry{}
	}
	return c
}

func (c *hashCache) save() {
	if c.path != "" {
		_ = saveJSON(c.path, c)
	}
}

func (c *hashCache) sum(path string) (string, int64, error) {
	st, err := os.Stat(path)
	if err != nil {
		return "", 0, err
	}
	if e, ok := c.Entries[path]; ok && e.Size == st.Size() && e.Time == st.ModTime().UnixNano() {
		return e.SHA, e.Size, nil
	}
	sum, err := fileSHA256(path)
	if err != nil {
		return "", 0, err
	}
	c.Entries[path] = cacheEntry{Size: st.Size(), Time: st.ModTime().UnixNano(), SHA: sum}
	return sum, st.Size(), nil
}

func fileSHA256(path string) (string, error) {
	f, err := os.Open(path)
	if err != nil {
		return "", err
	}
	defer func() { _ = f.Close() }()
	h := sha256.New()
	if _, err := io.Copy(h, f); err != nil {
		return "", err
	}
	return hex.EncodeToString(h.Sum(nil)), nil
}

// BuildManifest lists the game folder. modPath is the mod DLL hosts must run.
func BuildManifest(root, modPath string) (Manifest, error) {
	var m Manifest
	mod, err := fileSHA256(modPath)
	if err != nil {
		return m, fmt.Errorf("mod DLL: %w", err)
	}
	m.ModSHA256 = mod
	err = filepath.WalkDir(root, func(path string, d fs.DirEntry, err error) error {
		if err != nil || d.IsDir() {
			return err
		}
		rel, err := filepath.Rel(root, path)
		if err != nil {
			return err
		}
		rel = filepath.ToSlash(rel)
		if skipFile(rel) {
			return nil
		}
		st, err := os.Stat(path) // follows a linked file
		if err != nil || !st.Mode().IsRegular() {
			return nil
		}
		sum, err := fileSHA256(path)
		if err != nil {
			return err
		}
		m.Files = append(m.Files, ManifestFile{Path: rel, Size: st.Size(), SHA256: sum})
		return nil
	})
	sort.Slice(m.Files, func(i, j int) bool { return m.Files[i].Path < m.Files[j].Path })
	return m, err
}

// ManifestDigest names one version of a manifest.
func ManifestDigest(raw []byte) string {
	sum := sha256.Sum256(raw)
	return hex.EncodeToString(sum[:])
}

// ParseManifest reads a manifest and refuses paths that leave the folder.
func ParseManifest(raw []byte) (Manifest, error) {
	var m Manifest
	if err := json.Unmarshal(raw, &m); err != nil {
		return m, fmt.Errorf("manifest: %w", err)
	}
	if len(m.Files) == 0 || len(m.ModSHA256) != 64 {
		return m, fmt.Errorf("manifest: empty")
	}
	for _, f := range m.Files {
		if !filepath.IsLocal(filepath.FromSlash(f.Path)) || strings.Contains(f.Path, `\`) || skipFile(f.Path) {
			return m, fmt.Errorf("manifest: bad path %q", clip(f.Path, 100))
		}
	}
	return m, nil
}

// CheckFiles compares the game folder with the manifest.
func CheckFiles(root string, m Manifest, cache *hashCache) FilesInfo {
	info := FilesInfo{Total: len(m.Files)}
	digest := sha256.New()
	note := func(what, path string) {
		if len(info.Examples) < 10 {
			info.Examples = append(info.Examples, what+": "+path)
		}
	}
	for _, f := range m.Files {
		path := filepath.Join(root, filepath.FromSlash(f.Path))
		sum, size, err := cache.sum(path)
		switch {
		case err != nil:
			info.Missing++
			note("missing", f.Path)
		case sum != f.SHA256 || size != f.Size:
			info.Changed++
			note("changed", f.Path)
		}
		fmt.Fprintf(digest, "%s %d %s\n", f.Path, size, sum)
	}
	info.Digest = hex.EncodeToString(digest.Sum(nil))
	cache.save()
	return info
}

// OK means every listed file is there and unchanged.
func (f FilesInfo) OK() bool { return f.Total > 0 && f.Missing == 0 && f.Changed == 0 }

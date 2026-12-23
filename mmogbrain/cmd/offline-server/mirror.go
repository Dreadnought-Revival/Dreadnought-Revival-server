package main

// The battle server is the player's own game executable with the battle-server
// mod beside it as wer.dll. Nothing is put into the game folder: the server
// runs from a folder in the offline data that looks like the game folder but
// holds only links to it (junctions on Windows, which need no administrator
// rights), a hard link (or copy) of the executable and its libraries, and the
// mod. Links are only ever removed one by one -- never with RemoveAll, which
// would follow into the game.

import (
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strings"
)

const gameExeName = "DreadGame-Win64-Shipping.exe"

// hookNames are libraries that mods and overlays place beside a game's
// executable so Windows loads them. The battle server must not load the
// player's; its own wer.dll is the offline package's mod.
var hookNames = map[string]bool{
	"wer.dll": true, "version.dll": true, "winmm.dll": true, "dxgi.dll": true, "d3d9.dll": true,
	"d3d11.dll": true, "dinput8.dll": true, "xinput1_3.dll": true, "xinput9_1_0.dll": true,
	"dsound.dll": true, "winhttp.dll": true, "dwmapi.dll": true, "dn_host_loadout.dll": true,
}

// prepareHost makes (or updates) the battle server folder for the game at
// gameExe and returns the executable to run.
func prepareHost(gameExe, hostDir, mod string) (string, error) {
	gameExe, err := filepath.Abs(gameExe)
	if err != nil {
		return "", err
	}
	if !strings.EqualFold(filepath.Base(gameExe), gameExeName) {
		return "", fmt.Errorf("the game is %s, not %s", gameExeName, filepath.Base(gameExe))
	}
	if _, err := os.Stat(gameExe); err != nil {
		return "", fmt.Errorf("the game was not found: %w", err)
	}
	win64 := filepath.Dir(gameExe)
	root := filepath.Dir(filepath.Dir(filepath.Dir(win64)))
	rel, err := filepath.Rel(root, win64)
	if err != nil || !strings.EqualFold(filepath.ToSlash(rel), "DreadGame/Binaries/Win64") {
		return "", fmt.Errorf("unexpected game folder layout at %s", win64)
	}
	if info, err := os.Stat(filepath.Join(root, "Engine")); err != nil || !info.IsDir() {
		return "", fmt.Errorf("the game's Engine folder is missing in %s", root)
	}
	if inside(hostDir, root) {
		return "", errors.New("the offline data must not be inside the game folder")
	}

	// The three folders that are real here; everything beside them is a link.
	parts := strings.Split(filepath.ToSlash(rel), "/")
	from, to := root, hostDir
	for _, part := range parts {
		if err := realDir(to); err != nil {
			return "", err
		}
		entries, err := os.ReadDir(from)
		if err != nil {
			return "", err
		}
		for _, e := range entries {
			if strings.EqualFold(e.Name(), part) || strings.EqualFold(e.Name(), "Saved") {
				continue
			}
			source := filepath.Join(from, e.Name())
			info, err := os.Stat(source) // follows a link in the game folder
			if err != nil || !info.IsDir() {
				continue // files above Win64 are not read by the game
			}
			if err := linkDir(source, filepath.Join(to, e.Name())); err != nil {
				return "", err
			}
		}
		from, to = filepath.Join(from, part), filepath.Join(to, part)
	}
	if err := realDir(to); err != nil {
		return "", err
	}
	entries, err := os.ReadDir(win64)
	if err != nil {
		return "", err
	}
	for _, e := range entries {
		name := strings.ToLower(e.Name())
		wanted := name == strings.ToLower(gameExeName) || name == "steam_appid.txt" ||
			(strings.HasSuffix(name, ".dll") && !hookNames[name])
		if !wanted || e.IsDir() {
			continue
		}
		if err := linkOrCopy(filepath.Join(win64, e.Name()), filepath.Join(to, e.Name())); err != nil {
			return "", err
		}
	}
	// The mod is always a copy: the package may be updated under it.
	if err := copyFile(mod, filepath.Join(to, "wer.dll")); err != nil {
		return "", fmt.Errorf("copy the battle server mod: %w", err)
	}
	return filepath.Join(to, filepath.Base(gameExe)), nil
}

func inside(path, dir string) bool {
	rel, err := filepath.Rel(dir, path)
	return err == nil && rel != ".." && !strings.HasPrefix(rel, ".."+string(filepath.Separator))
}

// realDir makes path a folder of our own. A link there (from an older layout)
// is removed, so that nothing is ever written through it.
func realDir(path string) error {
	if _, err := os.Readlink(path); err == nil {
		if err := os.Remove(path); err != nil {
			return err
		}
	}
	return os.MkdirAll(path, 0o700)
}

// linkDir makes link point at the folder target.
func linkDir(target, link string) error {
	if current, err := os.Readlink(link); err == nil {
		if samePath(current, target) {
			return nil
		}
		if err := os.Remove(link); err != nil { // the link, not what it shows
			return err
		}
	} else if _, err := os.Lstat(link); err == nil {
		// A Unix link (Wine without junctions) reads as the folder it leads to.
		if sameDir(link, target) {
			return nil
		}
		return fmt.Errorf("%s is in the way", link)
	}
	if err := makeDirLink(target, link); err != nil {
		return fmt.Errorf("link %s: %w", link, err)
	}
	if info, err := os.Stat(link); err != nil || !info.IsDir() {
		return fmt.Errorf("link %s does not lead to %s", link, target)
	}
	return nil
}

// sameDir reports whether both paths lead to one and the same folder.
func sameDir(a, b string) bool {
	x, xerr := os.Stat(a)
	y, yerr := os.Stat(b)
	return xerr == nil && yerr == nil && x.IsDir() && os.SameFile(x, y)
}

func samePath(a, b string) bool {
	clean := func(p string) string { return filepath.Clean(strings.TrimPrefix(p, `\??\`)) }
	return pathsEqual(clean(a), clean(b))
}

// linkOrCopy makes dst the same file as src: a hard link where the file system
// allows it, else a copy, redone when the game was updated.
func linkOrCopy(src, dst string) error {
	want, err := os.Stat(src)
	if err != nil {
		return err
	}
	if have, err := os.Stat(dst); err == nil {
		if os.SameFile(want, have) || (have.Size() == want.Size() && have.ModTime().Equal(want.ModTime())) {
			return nil
		}
	}
	if err := os.Remove(dst); err != nil && !errors.Is(err, os.ErrNotExist) {
		return err
	}
	if os.Link(src, dst) == nil {
		return nil
	}
	if err := copyFile(src, dst); err != nil {
		return err
	}
	return os.Chtimes(dst, want.ModTime(), want.ModTime())
}

func copyFile(src, dst string) error {
	in, err := os.Open(src)
	if err != nil {
		return err
	}
	defer func() { _ = in.Close() }()
	// Never write into an existing file: it may be a hard link to the game.
	if err := os.Remove(dst); err != nil && !errors.Is(err, os.ErrNotExist) {
		return err
	}
	out, err := os.OpenFile(dst, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0o700)
	if err != nil {
		return err
	}
	_, err = io.Copy(out, in)
	if cerr := out.Close(); err == nil {
		err = cerr
	}
	return err
}

package main

import (
	"os"
	"path/filepath"
	"runtime"
	"slices"
	"testing"
)

func writeFile(t *testing.T, path, text string) {
	t.Helper()
	if err := os.MkdirAll(filepath.Dir(path), 0o700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, []byte(text), 0o700); err != nil {
		t.Fatal(err)
	}
}

// fakeGame makes a folder laid out like the game, with mods beside the exe.
func fakeGame(t *testing.T, exe string) string {
	t.Helper()
	root := filepath.Join(t.TempDir(), "Dreadnought", "DreadGame")
	win64 := filepath.Join(root, "DreadGame", "Binaries", "Win64")
	writeFile(t, filepath.Join(win64, gameExeName), exe)
	for _, f := range []string{"python27.dll", "steam_appid.txt", "dxgi.dll", "wer.dll", "dn_host_bc_ai.txt", "debug.log", "other.exe"} {
		writeFile(t, filepath.Join(win64, f), "game "+f)
	}
	writeFile(t, filepath.Join(root, "Engine", "Config", "Base.ini"), "engine")
	writeFile(t, filepath.Join(root, "DreadGame", "Content", "Paks", "a.pak"), "pak")
	writeFile(t, filepath.Join(root, "DreadGame", "Binaries", "ThirdParty", "x.dll"), "third")
	writeFile(t, filepath.Join(root, "Manifest.txt"), "m")
	return filepath.Join(win64, gameExeName)
}

func listTree(t *testing.T, root string) []string {
	t.Helper()
	var out []string
	err := filepath.Walk(root, func(path string, info os.FileInfo, err error) error {
		if err != nil {
			return err
		}
		if !info.IsDir() {
			data, err := os.ReadFile(path)
			if err != nil {
				return err
			}
			rel, _ := filepath.Rel(root, path)
			out = append(out, rel+"="+string(data))
		}
		return nil
	})
	if err != nil {
		t.Fatal(err)
	}
	return out
}

func TestBattleServerFolderLeavesTheGameAlone(t *testing.T) {
	if runtime.GOOS == "windows" {
		t.Skip("the fake files are not programs; junctions are tried by an end to end run")
	}
	exe := fakeGame(t, "the exe")
	root := filepath.Dir(filepath.Dir(filepath.Dir(filepath.Dir(exe))))
	before := listTree(t, root)
	host := filepath.Join(t.TempDir(), "host")
	mod := filepath.Join(t.TempDir(), "mod.dll")
	writeFile(t, mod, "the mod")

	check := func(exe, content string) {
		t.Helper()
		got, err := prepareHost(exe, host, mod)
		if err != nil {
			t.Fatal(err)
		}
		win64 := filepath.Join(host, "DreadGame", "Binaries", "Win64")
		if got != filepath.Join(win64, gameExeName) {
			t.Fatalf("exe %s", got)
		}
		entries, err := os.ReadDir(win64)
		if err != nil {
			t.Fatal(err)
		}
		var names []string
		for _, e := range entries {
			names = append(names, e.Name())
		}
		want := []string{gameExeName, "python27.dll", "steam_appid.txt", "wer.dll"}
		if !slices.Equal(names, want) {
			t.Errorf("beside the exe: %v, want %v", names, want)
		}
		for path, text := range map[string]string{
			got: content, filepath.Join(win64, "wer.dll"): "the mod",
			filepath.Join(host, "Engine", "Config", "Base.ini"):                 "engine",
			filepath.Join(host, "DreadGame", "Content", "Paks", "a.pak"):        "pak",
			filepath.Join(host, "DreadGame", "Binaries", "ThirdParty", "x.dll"): "third",
		} {
			if data, err := os.ReadFile(path); err != nil || string(data) != text {
				t.Errorf("%s: %q %v", path, data, err)
			}
		}
	}
	check(exe, "the exe")
	check(exe, "the exe") // and again over what is there

	// The game was installed elsewhere: links and files follow.
	check(fakeGame(t, "a newer exe"), "a newer exe")

	if after := listTree(t, root); !slices.Equal(before, after) {
		t.Errorf("the first game folder changed:\n%v\n%v", before, after)
	}
	if _, err := prepareHost(exe, filepath.Join(root, "offline"), mod); err == nil {
		t.Error("made the folder inside the game")
	}
	if _, err := prepareHost(mod, host, mod); err == nil {
		t.Error("took another program for the game")
	}
}

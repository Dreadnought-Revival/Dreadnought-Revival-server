//go:build windows

package main

import (
	"os"
	"path/filepath"
	"testing"
	"time"
)

// Wine without junctions gets a Unix link from ln. It must lead to the folder,
// and a later start must accept it. Wine only.
func TestWineUnixLinkFallback(t *testing.T) {
	if unixName.Find() != nil {
		t.Skip("not under Wine")
	}
	// Not t.TempDir: Windows calls cannot remove the link, and a recursive
	// delete would follow it.
	dir, err := os.MkdirTemp("", "dn-unixlink-")
	if err != nil {
		t.Fatal(err)
	}
	target, link := filepath.Join(dir, "game", "Engine"), filepath.Join(dir, "host", "Engine")
	for _, d := range []string{target, filepath.Dir(link)} {
		if err := os.MkdirAll(d, 0o700); err != nil {
			t.Fatal(err)
		}
	}
	if err := os.WriteFile(filepath.Join(target, "keep.txt"), []byte("game"), 0o600); err != nil {
		t.Fatal(err)
	}
	_ = makeUnixLink(target, link) // its exit status says nothing
	for wait := 0; wait < 30 && !sameDir(link, target); wait++ {
		time.Sleep(100 * time.Millisecond)
	}
	if !sameDir(link, target) {
		t.Fatal("the link does not lead to the folder")
	}
	if err := linkDir(target, link); err != nil {
		t.Errorf("second start: %v", err)
	}
	if err := linkDir(filepath.Join(dir, "game"), link); err == nil {
		t.Error("a link to another folder was accepted")
	}
}

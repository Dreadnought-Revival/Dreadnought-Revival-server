package agent

// The game is started from a folder of the agent's own: a link for every file
// of the manifest and the mod DLL beside the exe. The owner's game folder is
// only read; nothing is added to it, and files that are not in the manifest
// (other DLLs, saves) are not seen by the battle server.

import (
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strings"
)

// buildMirror (re)makes dst and returns the exe in it.
func buildMirror(root, dst, modPath string, m Manifest) (string, error) {
	absRoot, err := filepath.EvalSymlinks(root)
	if err != nil {
		return "", err
	}
	parent, err := filepath.EvalSymlinks(filepath.Dir(dst))
	if err != nil {
		return "", err
	}
	absDst := filepath.Join(parent, filepath.Base(dst))
	if within(absDst, absRoot) || within(absRoot, absDst) {
		return "", errors.New("the agent's folder and the game folder must not contain each other")
	}
	sum, err := fileSHA256(modPath)
	if err != nil || sum != m.ModSHA256 {
		return "", fmt.Errorf("mod DLL does not match the server's checksum")
	}
	// RemoveAll removes links, never what they point to.
	if err := os.RemoveAll(absDst); err != nil {
		return "", err
	}
	for _, f := range m.Files {
		to := filepath.Join(absDst, filepath.FromSlash(f.Path))
		if err := os.MkdirAll(filepath.Dir(to), 0o700); err != nil {
			return "", err
		}
		if err := os.Symlink(filepath.Join(absRoot, filepath.FromSlash(f.Path)), to); err != nil {
			return "", err
		}
	}
	bin := filepath.Join(absDst, filepath.FromSlash(binaryDir))
	if err := os.MkdirAll(bin, 0o700); err != nil {
		return "", err
	}
	if err := copyFile(modPath, filepath.Join(bin, "wer.dll")); err != nil {
		return "", err
	}
	return filepath.Join(bin, exeName), nil
}

func within(path, dir string) bool {
	rel, err := filepath.Rel(dir, path)
	return err == nil && (rel == "." || (rel != ".." && !strings.HasPrefix(rel, ".."+string(filepath.Separator))))
}

func copyFile(src, dst string) error {
	in, err := os.Open(src)
	if err != nil {
		return err
	}
	defer func() { _ = in.Close() }()
	out, err := os.OpenFile(dst, os.O_WRONLY|os.O_CREATE|os.O_TRUNC, 0o600)
	if err != nil {
		return err
	}
	_, err = io.Copy(out, in)
	if cerr := out.Close(); err == nil {
		err = cerr
	}
	return err
}

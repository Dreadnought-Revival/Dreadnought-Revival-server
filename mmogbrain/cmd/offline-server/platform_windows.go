//go:build windows

package main

import (
	"encoding/binary"
	"errors"
	"fmt"
	"os"
	"os/exec"
	"strings"
	"syscall"
	"time"
	"unicode/utf16"
	"unsafe"

	"golang.org/x/sys/windows"
)

const exeSuffix = ".exe"

// guardChildren puts this process into a job that kills its members when the
// last handle closes. Every service, and the battle server they start, is born
// into it, so none survives however this process ends.
func guardChildren() error {
	job, err := windows.CreateJobObject(nil, nil)
	if err != nil {
		return err
	}
	info := windows.JOBOBJECT_EXTENDED_LIMIT_INFORMATION{
		BasicLimitInformation: windows.JOBOBJECT_BASIC_LIMIT_INFORMATION{LimitFlags: windows.JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE},
	}
	if _, err := windows.SetInformationJobObject(job, windows.JobObjectExtendedLimitInformation,
		uintptr(unsafe.Pointer(&info)), uint32(unsafe.Sizeof(info))); err != nil {
		return err
	}
	// The handle stays open for the life of the process.
	return windows.AssignProcessToJobObject(job, windows.CurrentProcess())
}

func configureChild(cmd *exec.Cmd, lowPriority bool) {
	flags := uint32(windows.CREATE_NO_WINDOW)
	if lowPriority {
		flags |= windows.BELOW_NORMAL_PRIORITY_CLASS
	}
	cmd.SysProcAttr = &syscall.SysProcAttr{HideWindow: true, CreationFlags: flags}
}

func killChild(cmd *exec.Cmd) {
	if cmd.Process != nil {
		_ = cmd.Process.Kill()
	}
}

func pathsEqual(a, b string) bool { return strings.EqualFold(a, b) }

// makeDirLink makes a junction. Wine older than junction support gets a Unix
// symbolic link instead, which nothing but Wine and ln can remove again.
func makeDirLink(target, link string) error {
	err := makeJunction(target, link)
	if err == nil {
		return nil
	}
	if unixName == nil || unixName.Find() != nil { // not Wine
		return err
	}
	_ = os.Remove(link) // the empty folder a failed junction leaves
	// start.exe reports exit status 4 for an ln that worked (seen under
	// GE-Proton 11), so what counts is where the link leads.
	uerr := makeUnixLink(target, link)
	for wait := 0; wait < 30; wait++ {
		if sameDir(link, target) {
			return nil
		}
		time.Sleep(100 * time.Millisecond)
	}
	return errors.Join(err, uerr)
}

func makeJunction(target, link string) error {
	if err := os.Mkdir(link, 0o700); err != nil {
		return err
	}
	done := false
	defer func() {
		if !done {
			_ = os.Remove(link)
		}
	}()
	name, err := windows.UTF16PtrFromString(link)
	if err != nil {
		return err
	}
	h, err := windows.CreateFile(name, windows.GENERIC_WRITE, 0, nil, windows.OPEN_EXISTING,
		windows.FILE_FLAG_BACKUP_SEMANTICS|windows.FILE_FLAG_OPEN_REPARSE_POINT, 0)
	if err != nil {
		return err
	}
	defer func() { _ = windows.CloseHandle(h) }()

	substitute := utf16.Encode([]rune(`\??\` + target))
	printed := utf16.Encode([]rune(target))
	// REPARSE_DATA_BUFFER, mount point: the header, four offsets and lengths,
	// then both names, each ending in a zero.
	pathLen := (len(substitute) + 1 + len(printed) + 1) * 2
	buf := make([]byte, 16+pathLen)
	le := binary.LittleEndian
	le.PutUint32(buf, windows.IO_REPARSE_TAG_MOUNT_POINT)
	le.PutUint16(buf[4:], uint16(8+pathLen))
	le.PutUint16(buf[10:], uint16(len(substitute)*2))
	le.PutUint16(buf[12:], uint16((len(substitute)+1)*2))
	le.PutUint16(buf[14:], uint16(len(printed)*2))
	at := 16
	for _, name := range [][]uint16{substitute, printed} {
		for _, c := range name {
			le.PutUint16(buf[at:], c)
			at += 2
		}
		at += 2
	}
	var returned uint32
	if err := windows.DeviceIoControl(h, windows.FSCTL_SET_REPARSE_POINT, &buf[0], uint32(len(buf)), nil, 0, &returned, nil); err != nil {
		return err
	}
	done = true
	return nil
}

// unixName is Wine's own function for the Unix path behind a Windows one.
var unixName = windows.NewLazySystemDLL("kernel32.dll").NewProc("wine_get_unix_file_name")

func unixPath(path string) (string, error) {
	p, err := windows.UTF16PtrFromString(path)
	if err != nil {
		return "", err
	}
	r, _, _ := unixName.Call(uintptr(unsafe.Pointer(p)))
	if r == 0 {
		return "", fmt.Errorf("no Unix path for %s", path)
	}
	out := windows.BytePtrToString(*(**byte)(unsafe.Pointer(&r))) // a C string Wine allocated
	// Wine allocated the string; this short-lived use does not free it.
	return out, nil
}

func makeUnixLink(target, link string) error {
	t, err := unixPath(target)
	if err != nil {
		return err
	}
	l, err := unixPath(link)
	if err != nil {
		return err
	}
	cmd := exec.Command("start.exe", "/wait", "/unix", "/bin/ln", "-sfn", t, l)
	cmd.SysProcAttr = &syscall.SysProcAttr{HideWindow: true}
	return cmd.Run()
}

func lockData(path string) (func(), error) {
	name, err := windows.UTF16PtrFromString(path)
	if err != nil {
		return nil, err
	}
	// No sharing: a second offline-server cannot open it.
	h, err := windows.CreateFile(name, windows.GENERIC_WRITE, 0, nil, windows.OPEN_ALWAYS, windows.FILE_ATTRIBUTE_NORMAL, 0)
	if err != nil {
		return nil, err
	}
	return func() { _ = windows.CloseHandle(h) }, nil
}

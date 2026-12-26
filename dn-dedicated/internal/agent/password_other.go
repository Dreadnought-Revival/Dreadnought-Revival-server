//go:build !linux

package agent

import "os"

func noEcho(*os.File) (restore func(), ok bool) { return func() {}, false }

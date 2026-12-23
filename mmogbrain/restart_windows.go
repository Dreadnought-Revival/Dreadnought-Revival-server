package main

import (
	"os"
	"os/exec"
)

// On Windows mmogbrain runs only as a player's offline server, which the
// launcher starts and stops. The dashboard's restart needs bash and
// start-services.sh, and launchRestartHelper refuses without them.

func exitSelf() { os.Exit(0) }

func detachSession(*exec.Cmd) {}

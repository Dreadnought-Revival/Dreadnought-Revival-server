package main

import (
	"testing"
	"time"
)

// The log-only checks run beside the payout: while one waits (here for the
// caps), the local host's result goes on.
func TestLocalHostChecksDoNotHoldUpThePayout(t *testing.T) {
	database := hostTestDB(t)
	hostTestMatch(t, database, "L1", "TDM", "", 10*time.Minute)
	hostCapCache.Lock()
	done := make(chan struct{})
	go func() {
		logLocalHostChecks("result", hostTestReport("L1", hostTestA, 1, ""))
		close(done)
	}()
	select {
	case <-done:
	case <-time.After(2 * time.Second):
		t.Error("the payout waited for the log-only checks")
	}
	hostCapCache.Unlock()
	<-done
}

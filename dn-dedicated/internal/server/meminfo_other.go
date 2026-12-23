//go:build !linux

package server

import "runtime"

// totalMemoryBytes is not implemented off Linux; the cap then defaults to none.
func totalMemoryBytes() int64 { return 0 }

// availableMemoryBytes is not implemented off Linux either.
func availableMemoryBytes() int64 { return 0 }

// usableCPUs is Go's CPU count off Linux.
func usableCPUs() int { return runtime.NumCPU() }

// usedCPUSeconds is not implemented off Linux; the CPU rule alone decides.
func usedCPUSeconds() float64 { return 0 }

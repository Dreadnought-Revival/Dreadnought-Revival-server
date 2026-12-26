package main

import "dn-dedicated/internal/agent"

// cmdAgent hosts matches for a main server on another machine (internal/agent).
func cmdAgent(argv []string) error { return agent.Main(argv) }

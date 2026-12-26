package matchmaker

// Matches on community-run hosts (package remotehost). The local battle-server
// manager stays the default and the fallback; with no approved host nothing
// here changes what the matchmaker does.

import (
	"strings"

	"github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/remotehost"
)

// RemoteHosts is what the matchmaker needs from remotehost.Manager.
type RemoteHosts interface {
	Prefer() bool
	Place(spec remotehost.MatchSpec) (remotehost.Placement, bool)
	State(instanceID string) (known, ready, running bool)
	Stop(instanceID string)
	AddPlayers(battleMatchID string, players []string)
	JoinAllowed(hostID string, players []string) bool
}

func isRemoteInstance(instanceID string) bool {
	return strings.HasPrefix(instanceID, remotehost.InstancePrefix)
}

// hostedMatch is where a formed match runs. hostID "" is the local host.
type hostedMatch struct {
	ip                        string
	port                      int
	instanceID, battleMatchID string
	hostID                    string
	trial                     bool
}

// startHost starts the match on the local host or a remote one. spec is nil
// for a match that only the local host may run.
func (m *Matchmaker) startHost(spec *remotehost.MatchSpec, local func() (string, int, string, string, error)) (hostedMatch, error) {
	remote := func() (hostedMatch, bool) {
		if m.Remote == nil || spec == nil {
			return hostedMatch{}, false
		}
		p, ok := m.Remote.Place(*spec)
		return hostedMatch{p.IP, p.Port, p.InstanceID, p.MatchID, p.HostID, p.Trial}, ok
	}
	prefer := m.Remote != nil && spec != nil && m.Remote.Prefer()
	if prefer {
		if h, ok := remote(); ok {
			return h, nil
		}
	}
	ip, port, instanceID, battleMatchID, err := local()
	if err != nil {
		if !prefer {
			if h, ok := remote(); ok {
				return h, nil
			}
		}
		return hostedMatch{}, err
	}
	return hostedMatch{ip: ip, port: port, instanceID: instanceID, battleMatchID: battleMatchID}, nil
}

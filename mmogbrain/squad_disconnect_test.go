package main

// A player's squad membership against their game connections, driven through
// handleMmogConn with a logged-in test client.

import (
	"bytes"
	"io"
	"net"
	"sync"
	"testing"
	"time"

	"github.com/golang-jwt/jwt/v5"
	"github.com/sirupsen/logrus"

	"github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/protocol"
)

const (
	squadTestA = "a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1"
	squadTestB = "b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2"
	squadTestC = "c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3"
)

type testGameClient struct {
	t      *testing.T
	conn   net.Conn
	done   chan struct{}
	cipher *protocol.StreamCipher

	mu       sync.Mutex
	received [][]byte // payloads from the server, decrypted
}

// useSquadTestServer gives a test its own squad hub, database and JWT secret.
// Call it before the first login: the connections are closed first.
func useSquadTestServer(t *testing.T) {
	t.Helper()
	useTempMmogPlayerStateDB(t)
	oldSecret, oldSquads := mmogJWTSecret(), squadHubInstance
	setMmogJWTSecret([]byte("test-secret"))
	squadHubInstance = newSquadHub()
	t.Cleanup(func() { setMmogJWTSecret(oldSecret); squadHubInstance = oldSquads })
}

// loginTestGameClient does the handshake, logs pid in and pings once.
func loginTestGameClient(t *testing.T, pid string) *testGameClient {
	t.Helper()
	log := logrus.New()
	log.SetOutput(io.Discard)
	client, server := net.Pipe()
	c := &testGameClient{t: t, conn: client, done: make(chan struct{})}
	go func() { handleMmogConn(log, server); close(c.done) }()
	t.Cleanup(c.close)
	_ = client.SetDeadline(time.Now().Add(30 * time.Second))

	packet := func(size int, msgType uint16) []byte {
		p := protocol.AppendHeader(nil, uint16(size), msgType)
		return append(p, make([]byte, size-len(p))...)
	}
	buf := make([]byte, 256)
	for _, step := range [][]byte{packet(47, 0x10), packet(22, 0x12)} {
		c.write(step)
		if _, err := client.Read(buf); err != nil {
			t.Fatalf("handshake: %v", err)
		}
	}
	key := protocol.DeriveSessionKey(make([]byte, 16)) // packet() sends a zero nonce
	c.cipher = protocol.NewStreamCipher(key, 5)
	go c.read(protocol.NewStreamCipher(key, 0))

	token := mustSignTestJWT(t, jwt.MapClaims{"sub": pid, "user_id": pid, "iss": protocol.GatewayJWTIssuer,
		"aud": "launcher", "realm": "dreadnought.pc-us", "exp": time.Now().Add(time.Hour).Unix()})
	login := protocol.AppendStringField(nil, "RT", "YA_UserLogin")
	login = protocol.AppendStringField(login, "Ticket", token)
	c.write(c.cipher.Encrypt(protocol.BuildResponseFrame([16]byte{1}, 0x0900, login)))
	c.ping()
	return c
}

func (c *testGameClient) write(b []byte) {
	c.t.Helper()
	if _, err := c.conn.Write(b); err != nil {
		c.t.Fatalf("write to the server: %v", err)
	}
}

// ping sends two: the server reads the second only when it has finished with
// the first, pushes included.
func (c *testGameClient) ping() {
	c.t.Helper()
	for range 2 {
		c.write(c.cipher.Encrypt(protocol.BuildPingResponseFrame([16]byte{2}, 0x10)))
	}
}

func (c *testGameClient) read(cipher *protocol.StreamCipher) {
	buf := make([]byte, 32*1024)
	var plain []byte
	for {
		n, err := c.conn.Read(buf)
		if n > 0 {
			frames, rest := protocol.ParseAppFrames(append(plain, cipher.Decrypt(buf[:n])...))
			plain = rest
			c.mu.Lock()
			for _, f := range frames {
				c.received = append(c.received, f.Payload)
			}
			c.mu.Unlock()
		}
		if err != nil {
			return
		}
	}
}

// got is the last payload of that type the server sent, or nil.
func (c *testGameClient) got(rt string) []byte {
	c.mu.Lock()
	defer c.mu.Unlock()
	for i := len(c.received) - 1; i >= 0; i-- {
		if bytes.Contains(c.received[i], protocol.AppendStringField(nil, "RT", rt)) {
			return c.received[i]
		}
	}
	return nil
}

// close ends the connection and waits for the server to be done with it.
func (c *testGameClient) close() {
	_ = c.conn.Close()
	<-c.done
}

func formSquadOf(t *testing.T, leader string, others ...string) {
	t.Helper()
	for _, pid := range others {
		squadHubInstance.invite(leader, pid)
		squadHubInstance.accept(pid, leader)
		if id := squadHubInstance.squadIDOf(pid); id == "" || id != squadHubInstance.squadIDOf(leader) {
			t.Fatalf("%s did not join %s", pid[:2], leader[:2])
		}
	}
}

// The game is restarted while the server still holds the earlier connection (it
// never saw it end). The new client has no squad, so neither does the player.
func TestLoginOverAnOpenConnectionLeavesTheSquad(t *testing.T) {
	useSquadTestServer(t)
	loginTestGameClient(t, squadTestA) // stays open and silent
	b := loginTestGameClient(t, squadTestB)
	formSquadOf(t, squadTestA, squadTestB)

	loginTestGameClient(t, squadTestA)

	if id := squadHubInstance.squadIDOf(squadTestA); id != "" {
		t.Error("the restarted player is still in the squad")
	}
	b.ping()
	time.Sleep(50 * time.Millisecond) // the client side of the pipe
	if p := b.got("YA_SquadLeave"); p == nil || !squadField(p, "pid", squadTestB) {
		t.Errorf("the other member was not told the squad is gone: %q", p)
	}
}

// The report: the leader closes the game and the squad does not change, because
// an earlier connection of theirs was still counted.
func TestClosingTheGameLeavesTheSquadDespiteAnEarlierConnection(t *testing.T) {
	useSquadTestServer(t)
	loginTestGameClient(t, squadTestA) // stays open and silent
	b := loginTestGameClient(t, squadTestB)
	loginTestGameClient(t, squadTestC)
	a := loginTestGameClient(t, squadTestA)
	formSquadOf(t, squadTestA, squadTestB, squadTestC)

	a.close()

	if id := squadHubInstance.squadIDOf(squadTestA); id != "" {
		t.Error("the leader who closed the game is still in the squad")
	}
	if squadHubInstance.isOnline(squadTestA) {
		t.Error("the leader who closed the game still counts as online")
	}
	b.ping()
	time.Sleep(50 * time.Millisecond)
	p := b.got("YA_SquadInfo")
	if p == nil || !squadField(p, "PIDLeader", squadTestB) || squadField(p, "PID", squadTestA) {
		t.Errorf("the next member's squad update %q, want them as leader without the one who left", p)
	}
}

// The earlier connection ends, or pings, after the new one is in use: it
// neither removes the player from the squad nor takes their pushes.
func TestEarlierConnectionDoesNotTouchTheNewSession(t *testing.T) {
	useSquadTestServer(t)
	old := loginTestGameClient(t, squadTestA)
	loginTestGameClient(t, squadTestB)
	loginTestGameClient(t, squadTestA)
	formSquadOf(t, squadTestA, squadTestB)
	squadHubInstance.drainPushes(squadTestA)

	squadHubInstance.push(squadTestA, buildSquadLeavePayload(squadTestC, squadTestC))
	old.ping()
	if n := len(squadHubInstance.drainPushes(squadTestA)); n != 1 {
		t.Errorf("%d pushes left for the new connection, want 1", n)
	}

	old.close()
	if squadHubInstance.squadIDOf(squadTestA) == "" || !squadHubInstance.isOnline(squadTestA) {
		t.Error("the earlier connection's end took the player out of the new squad")
	}
}

package main

import (
	"io"
	"net"
	"testing"
	"time"

	"github.com/sirupsen/logrus"

	"github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/protocol"
)

// The client's ping timer can fire on a fresh mmog connection. Seen live both
// before the hello and between hello and digest; either closed the socket and
// left the player at "Login failed".
func TestPingDuringHandshakeKeepsTheConnection(t *testing.T) {
	log := logrus.New()
	log.SetOutput(io.Discard)
	client, server := net.Pipe()
	done := make(chan struct{})
	go func() { handleMmogConn(log, server); close(done) }()
	defer func() { _ = client.Close(); <-done }()
	_ = client.SetDeadline(time.Now().Add(5 * time.Second))

	ping := protocol.BuildPingResponseFrame([16]byte{1, 2, 3}, 0x10) // same shape as the client's ping
	packet := func(size int, msgType uint16) []byte {
		p := protocol.AppendHeader(nil, uint16(size), msgType)
		return append(p, make([]byte, size-len(p))...)
	}
	send := func(b []byte) {
		t.Helper()
		if _, err := client.Write(b); err != nil {
			t.Fatalf("server closed the connection: %v", err)
		}
	}
	reply := func(wantType byte) {
		t.Helper()
		buf := make([]byte, 256)
		n, err := client.Read(buf)
		if err != nil || n < 6 || buf[4] != wantType {
			t.Fatalf("reply %x, err %v, want type %#x", buf[:n], err, wantType)
		}
	}

	send(append(append([]byte(nil), ping...), ping...)) // two in one read, as logged
	send(packet(47, 0x10))
	reply(0x11)
	send(ping)
	send(packet(22, 0x12))
	reply(0x16)

	// A plaintext ping after the digest: the client is about to switch its
	// cipher on, so a plaintext answer would put its decryptor out of step.
	// The first thing it reads must be the encrypted answer to the next ping.
	send(ping)
	key := protocol.DeriveSessionKey(make([]byte, 16)) // packet() sends a zero nonce
	send(protocol.NewStreamCipher(key, 5).Encrypt(ping))
	buf := make([]byte, 256)
	n, err := client.Read(buf)
	if err != nil {
		t.Fatalf("no answer to the encrypted ping: %v", err)
	}
	frames, rest := protocol.ParseAppFrames(protocol.NewStreamCipher(key, 0).Decrypt(buf[:n]))
	if len(frames) != 1 || len(rest) != 0 || !protocol.IsPingFrame(frames[0]) {
		t.Fatalf("first bytes after the handshake are not an encrypted ping answer: %x", buf[:n])
	}
}

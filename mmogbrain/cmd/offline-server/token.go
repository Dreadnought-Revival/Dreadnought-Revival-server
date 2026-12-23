package main

import (
	"time"

	"github.com/golang-jwt/jwt/v5"

	"github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/protocol"
)

// signToken makes the sign-in the launcher hands to the game: the claims
// auth-server gives a launcher token, signed with this run's own secret.
func signToken(secret []byte, p profile, now time.Time) (string, error) {
	return jwt.NewWithClaims(jwt.SigningMethodHS256, jwt.MapClaims{
		"user_id": p.PlayerID, "sub": p.PlayerID, "username": p.Username,
		"realm": "dreadnought.pc-us", "iss": protocol.GatewayJWTIssuer, "aud": "launcher",
		"iat": now.Unix(), "exp": now.Add(24 * time.Hour).Unix(),
		"user_groups": []string{"DREADNOUGHT PLAYER"},
	}).SignedString(secret)
}

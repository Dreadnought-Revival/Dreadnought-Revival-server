package main

import (
	"bytes"
	"encoding/json"
)

// firmamentJSON encodes a message for the client's Firmament (social) socket
// WITHOUT encoding/json's HTML escaping.
//
// json.Marshal writes the characters less-than, greater-than and ampersand as
// the escapes backslash-u003c, backslash-u003e and backslash-u0026 (safe
// inside an HTML page). The client's Firmament reader does not decode such
// escapes, so a chat line "<3" showed as "backslash-u003c3" in every chat box
// (player screenshot 2026-12-11, after the in-match chat decode put real < and
// > into lines; a lobby "&" had shown as "backslash-u0026" all along). Escaped
// quotes and backslashes it reads fine -- quote marks showed correctly. Plain
// UTF-8 is written as-is either way.
func firmamentJSON(v any) ([]byte, error) {
	var buf bytes.Buffer
	enc := json.NewEncoder(&buf)
	enc.SetEscapeHTML(false)
	if err := enc.Encode(v); err != nil {
		return nil, err
	}
	return bytes.TrimRight(buf.Bytes(), "\n"), nil
}

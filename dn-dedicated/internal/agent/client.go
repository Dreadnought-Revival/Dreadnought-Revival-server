package agent

// The connection to the main server: HTTPS only, the certificate verified
// against the server's CA, every request signed with the host's key.

import (
	"bytes"
	"context"
	"crypto/ed25519"
	"crypto/tls"
	"crypto/x509"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net"
	"net/http"
	"net/url"
	"strings"
	"sync/atomic"
	"time"
)

// maxReply bounds what is read from the server (the mod DLL is the largest).
const maxReply = 32 << 20

type Client struct {
	cfg  Config
	key  ed25519.PrivateKey
	http *http.Client
	skew atomic.Int64 // server time minus ours, seconds
}

// apiError is a non-200 answer.
type apiError struct {
	Status int
	Body   string
}

func (e apiError) Error() string {
	return fmt.Sprintf("server answered %d: %s", e.Status, strings.TrimSpace(clip(e.Body, 200)))
}

// newHTTPClient dials the configured address for every request, over IPv4 (the
// client connects to battle servers by IPv4, and the server takes the host's
// address from this connection), and checks the certificate against the CA for
// the name in the URL.
func newHTTPClient(server string, caPEM []byte) (*http.Client, error) {
	pool := x509.NewCertPool()
	if !pool.AppendCertsFromPEM(caPEM) {
		return nil, errors.New("the CA file holds no certificate")
	}
	dialer := &net.Dialer{Timeout: 10 * time.Second, KeepAlive: 30 * time.Second}
	return &http.Client{
		Timeout: 40 * time.Second,
		Transport: &http.Transport{
			DialContext: func(ctx context.Context, _, _ string) (net.Conn, error) {
				return dialer.DialContext(ctx, "tcp4", server)
			},
			TLSClientConfig:     &tls.Config{RootCAs: pool, MinVersion: tls.VersionTLS12},
			TLSHandshakeTimeout: 10 * time.Second,
			MaxIdleConnsPerHost: 8,
			IdleConnTimeout:     90 * time.Second,
		},
		CheckRedirect: func(*http.Request, []*http.Request) error { return http.ErrUseLastResponse },
	}, nil
}

func NewClient(cfg Config, key ed25519.PrivateKey, caPEM []byte) (*Client, error) {
	h, err := newHTTPClient(cfg.Server, caPEM)
	if err != nil {
		return nil, err
	}
	return &Client{cfg: cfg, key: key, http: h}, nil
}

func (c *Client) publicKey() []byte { return c.key.Public().(ed25519.PublicKey) }

// send makes one signed request. A refused time stamp is retried once with the
// server's clock.
func (c *Client) send(ctx context.Context, method, path string, body []byte, extra map[string]string) (int, []byte, string, error) {
	for attempt := 0; ; attempt++ {
		req, err := http.NewRequestWithContext(ctx, method, "https://"+c.cfg.ServerName+path, bytes.NewReader(body))
		if err != nil {
			return 0, nil, "", err
		}
		signed, err := Sign(c.key, method, path, body, time.Now().Unix()+c.skew.Load())
		if err != nil {
			return 0, nil, "", err
		}
		for k, v := range signed {
			req.Header.Set(k, v)
		}
		for k, v := range extra {
			req.Header.Set(k, v)
		}
		if len(body) > 0 {
			req.Header.Set("Content-Type", "application/json")
		}
		resp, err := c.http.Do(req)
		if err != nil {
			return 0, nil, "", err
		}
		data, err := io.ReadAll(io.LimitReader(resp.Body, maxReply))
		_ = resp.Body.Close()
		if err != nil {
			return 0, nil, "", err
		}
		if resp.StatusCode == http.StatusUnauthorized && attempt == 0 {
			if t, err := http.ParseTime(resp.Header.Get("Date")); err == nil {
				if d := t.Unix() - time.Now().Unix(); d > 30 || d < -30 {
					c.skew.Store(d)
					continue
				}
			}
		}
		return resp.StatusCode, data, resp.Header.Get("Content-Type"), nil
	}
}

// call posts in as JSON and decodes the reply into out (may be nil).
func (c *Client) call(ctx context.Context, name string, in, out any) error {
	body, err := json.Marshal(in)
	if err != nil {
		return err
	}
	status, data, _, err := c.send(ctx, http.MethodPost, APIPrefix+name, body, nil)
	if err != nil {
		return err
	}
	if status != http.StatusOK {
		return apiError{status, string(data)}
	}
	if out == nil {
		return nil
	}
	return json.Unmarshal(data, out)
}

func (c *Client) get(ctx context.Context, name string) ([]byte, error) {
	status, data, _, err := c.send(ctx, http.MethodGet, APIPrefix+name, nil, nil)
	if err != nil {
		return nil, err
	}
	if status != http.StatusOK {
		return nil, apiError{status, string(data)}
	}
	return data, nil
}

// signIn proves the owner's player account to the auth server, the launcher's
// own sign-in. The password goes only into this request; the token is returned
// for the enrolment and not kept.
func signIn(ctx context.Context, cfg Config, caPEM []byte, user string, password []byte) (string, error) {
	h, err := newHTTPClient(cfg.Server, caPEM)
	if err != nil {
		return "", err
	}
	form := url.Values{"username": {user}, "password": {string(password)}}.Encode()
	req, err := http.NewRequestWithContext(ctx, http.MethodPost, "https://"+cfg.AuthName+"/auth/", strings.NewReader(form))
	if err != nil {
		return "", err
	}
	req.Header.Set("Content-Type", "application/x-www-form-urlencoded")
	resp, err := h.Do(req)
	if err != nil {
		return "", err
	}
	defer func() { _ = resp.Body.Close() }()
	var out struct {
		AccessToken string `json:"access_token"`
	}
	if resp.StatusCode != http.StatusOK {
		return "", fmt.Errorf("sign-in refused (%d): check the name and password", resp.StatusCode)
	}
	if err := json.NewDecoder(io.LimitReader(resp.Body, 1<<16)).Decode(&out); err != nil || out.AccessToken == "" {
		return "", errors.New("sign-in: unexpected reply")
	}
	return out.AccessToken, nil
}

package main

import (
	"bytes"
	"crypto/rsa"
	"crypto/tls"
	"crypto/x509"
	"encoding/hex"
	"encoding/pem"
	"os"
	"path/filepath"
	"slices"
	"testing"
	"time"
)

func TestCertificates(t *testing.T) {
	p, err := ensureCerts(filepath.Join(t.TempDir(), "certs"), time.Now())
	if err != nil {
		t.Fatal(err)
	}
	ca, err := readCert(p.CACert)
	if err != nil {
		t.Fatal(err)
	}

	// The root the PC trusts: server authentication for this machine only.
	if !ca.IsCA || !ca.MaxPathLenZero || ca.KeyUsage != x509.KeyUsageCertSign {
		t.Errorf("CA: is %v, path length 0 %v, usage %v", ca.IsCA, ca.MaxPathLenZero, ca.KeyUsage)
	}
	if len(ca.ExtKeyUsage) != 1 || ca.ExtKeyUsage[0] != x509.ExtKeyUsageServerAuth {
		t.Errorf("CA extended usage %v", ca.ExtKeyUsage)
	}
	if !ca.PermittedDNSDomainsCritical || !slices.Equal(ca.PermittedDNSDomains, []string{"localhost", "127.0.0.1"}) {
		t.Errorf("CA names %v", ca.PermittedDNSDomains)
	}
	if len(ca.PermittedIPRanges) != 1 || ca.PermittedIPRanges[0].String() != "127.0.0.1/32" {
		t.Errorf("CA addresses %v", ca.PermittedIPRanges)
	}

	// Its private key is nowhere: no key in the folder belongs to it.
	entries, err := os.ReadDir(filepath.Dir(p.CACert))
	if err != nil {
		t.Fatal(err)
	}
	keys := 0
	for _, e := range entries {
		data, err := os.ReadFile(filepath.Join(filepath.Dir(p.CACert), e.Name()))
		if err != nil {
			t.Fatal(err)
		}
		for block, rest := pem.Decode(data); block != nil; block, rest = pem.Decode(rest) {
			if block.Type == "CERTIFICATE" {
				continue
			}
			key, err := x509.ParsePKCS1PrivateKey(block.Bytes)
			if err != nil {
				t.Fatalf("%s holds an unexpected %s", e.Name(), block.Type)
			}
			keys++
			if key.PublicKey.Equal(ca.PublicKey.(*rsa.PublicKey)) {
				t.Fatalf("the CA's private key was written to %s", e.Name())
			}
		}
	}
	if keys != 2 || len(entries) != 5 {
		t.Errorf("%d keys in %d files, want the two leaf keys in five files", keys, len(entries))
	}

	pool := x509.NewCertPool()
	pool.AddCert(ca)
	server := loadLeaf(t, p.ServerCert, p.ServerKey)
	for _, name := range []string{"127.0.0.1", "localhost"} {
		if _, err := server.Verify(x509.VerifyOptions{Roots: pool, DNSName: name, KeyUsages: []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth}}); err != nil {
			t.Errorf("gateway certificate for %s: %v", name, err)
		}
	}

	// Wine matches the address only as a DNS name (hostNames).
	if !slices.Contains(server.DNSNames, "127.0.0.1") {
		t.Errorf("gateway certificate names %v", server.DNSNames)
	}

	// What the game's pin looks at.
	fire := loadLeaf(t, p.FirmamentCert, p.FirmamentKey)
	if got := fire.Issuer.String(); got != "CN=Amazon RSA 2048 M01,O=Amazon,C=US" {
		t.Errorf("firmament issuer %q", got)
	}
	if got := hex.EncodeToString(fire.AuthorityKeyId); got != amazonKeyID {
		t.Errorf("firmament authority key %s", got)
	}
	if fire.IsCA || fire.CheckSignatureFrom(ca) == nil {
		t.Error("the firmament certificate is self-signed and no CA")
	}
}

func loadLeaf(t *testing.T, cert, key string) *x509.Certificate {
	t.Helper()
	pair, err := tls.LoadX509KeyPair(cert, key)
	if err != nil {
		t.Fatal(err)
	}
	leaf, err := x509.ParseCertificate(pair.Certificate[0])
	if err != nil {
		t.Fatal(err)
	}
	return leaf
}

func TestCertificatesArePerPCAndKept(t *testing.T) {
	now := time.Now()
	read := func(dir string, at time.Time) []byte {
		p, err := ensureCerts(dir, at)
		if err != nil {
			t.Fatal(err)
		}
		var all []byte
		for _, f := range []string{p.CACert, p.ServerKey, p.FirmamentKey} {
			data, err := os.ReadFile(f)
			if err != nil {
				t.Fatal(err)
			}
			all = append(all, data...)
		}
		return all
	}
	a, b := t.TempDir(), t.TempDir()
	first := read(a, now)
	if !bytes.Equal(first, read(a, now.Add(30*24*time.Hour))) {
		t.Error("certificates were made again while still good")
	}
	if bytes.Equal(first, read(b, now)) {
		t.Error("two PCs got the same certificates")
	}
	if bytes.Equal(first, read(a, now.Add(certLifetime))) {
		t.Error("expiring certificates were kept")
	}
}

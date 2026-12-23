package main

// Every PC makes its own certificates at first use; none of the server's are in
// the package. The CA signs the gateway certificate and its private key is then
// dropped -- it is never written -- so the root the PC trusts cannot sign
// anything else, ever. It is also limited to this machine's own names.

import (
	"crypto/rand"
	"crypto/rsa"
	"crypto/sha1" //nolint:gosec // key identifiers, not security
	"crypto/tls"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/asn1"
	"encoding/hex"
	"encoding/pem"
	"fmt"
	"math/big"
	"net"
	"os"
	"path/filepath"
	"slices"
	"time"
)

const (
	certLifetime = 5 * 365 * 24 * time.Hour
	// certRenewBefore: a set this close to expiry is made again.
	certRenewBefore = 30 * 24 * time.Hour
	// The game accepts the Firmament certificate only when its issuer is this
	// name and key identifier (X509_check_issued against Amazon's CA; it does
	// not verify the signature). scripts/gen-certs.sh has the evidence.
	amazonKeyID = "81b80e638a891218e5fa3b3b50959fe6e5901385"
)

var loopback = net.IPv4(127, 0, 0, 1)

// hostNames are the gateway's DNS names. The address is repeated as one: the
// game is given 127.0.0.1, and Wine's WinINet does not match it against an
// address entry (measured 2026-12-23 on GE-Proton: "certificate name invalid"
// with the address entry alone, accepted with this one). Windows uses the
// address entry.
var hostNames = []string{"localhost", "127.0.0.1"}

type certFiles struct {
	CACert, ServerCert, ServerKey, FirmamentCert, FirmamentKey string
}

func certPaths(dir string) certFiles {
	return certFiles{
		CACert:        filepath.Join(dir, "ca.crt"),
		ServerCert:    filepath.Join(dir, "server.crt"),
		ServerKey:     filepath.Join(dir, "server.key"),
		FirmamentCert: filepath.Join(dir, "firmament.crt"),
		FirmamentKey:  filepath.Join(dir, "firmament.key"),
	}
}

// ensureCerts returns this PC's certificates, making them when they are missing,
// incomplete or about to expire.
func ensureCerts(dir string, now time.Time) (certFiles, error) {
	p := certPaths(dir)
	if certsUsable(p, now) {
		return p, nil
	}
	if err := os.MkdirAll(dir, 0o700); err != nil {
		return p, err
	}
	if err := makeCerts(p, now); err != nil {
		return p, fmt.Errorf("make certificates: %w", err)
	}
	return p, nil
}

func certsUsable(p certFiles, now time.Time) bool {
	ca, err := readCert(p.CACert)
	if err != nil || now.Add(certRenewBefore).After(ca.NotAfter) {
		return false
	}
	server, err := tls.LoadX509KeyPair(p.ServerCert, p.ServerKey)
	if err != nil {
		return false
	}
	leaf, err := x509.ParseCertificate(server.Certificate[0])
	// A set from an older package with other names is made again.
	if err != nil || leaf.CheckSignatureFrom(ca) != nil || !slices.Equal(leaf.DNSNames, hostNames) {
		return false
	}
	_, err = tls.LoadX509KeyPair(p.FirmamentCert, p.FirmamentKey)
	return err == nil
}

func readCert(path string) (*x509.Certificate, error) {
	data, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	block, _ := pem.Decode(data)
	if block == nil {
		return nil, fmt.Errorf("%s is not a certificate", path)
	}
	return x509.ParseCertificate(block.Bytes)
}

func serial() (*big.Int, error) {
	return rand.Int(rand.Reader, new(big.Int).Lsh(big.NewInt(1), 127))
}

func keyID(pub *rsa.PublicKey) []byte {
	sum := sha1.Sum(x509.MarshalPKCS1PublicKey(pub)) //nolint:gosec
	return sum[:]
}

// RSA throughout: the Firmament server offers ECDHE_RSA suites only and the
// client's OpenSSL is from 2016.
func newKey() (*rsa.PrivateKey, error) { return rsa.GenerateKey(rand.Reader, 2048) }

func makeCerts(p certFiles, now time.Time) error {
	notBefore, notAfter := now.Add(-24*time.Hour), now.Add(certLifetime)

	// caKey lives in this function only. Do not write it anywhere.
	caKey, err := newKey()
	if err != nil {
		return err
	}
	var tag [3]byte
	if _, err := rand.Read(tag[:]); err != nil {
		return err
	}
	caSerial, err := serial()
	if err != nil {
		return err
	}
	ca := &x509.Certificate{
		SerialNumber: caSerial,
		// Named so that the player recognises it in the certificate lists.
		Subject: pkix.Name{Organization: []string{"Dreadnought Private Server"},
			CommonName: "Dreadnought Offline, this PC only (" + hex.EncodeToString(tag[:]) + ")"},
		NotBefore: notBefore, NotAfter: notAfter,
		IsCA: true, BasicConstraintsValid: true, MaxPathLen: 0, MaxPathLenZero: true,
		KeyUsage: x509.KeyUsageCertSign,
		// Server authentication and nothing else: not code, mail or clients.
		ExtKeyUsage: []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth},
		// Only this machine's names, should the key ever have leaked anyway.
		PermittedDNSDomainsCritical: true,
		PermittedDNSDomains:         hostNames,
		PermittedIPRanges:           []*net.IPNet{{IP: loopback.To4(), Mask: net.CIDRMask(32, 32)}},
		SubjectKeyId:                keyID(&caKey.PublicKey),
	}
	caDER, err := x509.CreateCertificate(rand.Reader, ca, ca, &caKey.PublicKey, caKey)
	if err != nil {
		return err
	}
	caCert, err := x509.ParseCertificate(caDER)
	if err != nil {
		return err
	}

	// The gateway (HTTPS, checked against the Windows certificate store). The
	// game is given 127.0.0.1 and resolves no name.
	serverKey, err := newKey()
	if err != nil {
		return err
	}
	serverSerial, err := serial()
	if err != nil {
		return err
	}
	serverDER, err := x509.CreateCertificate(rand.Reader, &x509.Certificate{
		SerialNumber: serverSerial,
		Subject:      pkix.Name{Organization: []string{"Dreadnought Private Server"}, CommonName: "localhost"},
		NotBefore:    notBefore, NotAfter: notAfter,
		BasicConstraintsValid: true,
		KeyUsage:              x509.KeyUsageDigitalSignature | x509.KeyUsageKeyEncipherment,
		ExtKeyUsage:           []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth},
		DNSNames:              hostNames,
		IPAddresses:           []net.IP{loopback},
		SubjectKeyId:          keyID(&serverKey.PublicKey),
	}, caCert, &serverKey.PublicKey, caKey)
	if err != nil {
		return err
	}

	// Firmament: its own key, signed by itself under Amazon's issuer name. It
	// is in no certificate store; only the game's pin looks at it.
	fireKey, err := newKey()
	if err != nil {
		return err
	}
	fireSerial, err := serial()
	if err != nil {
		return err
	}
	amazon, err := hex.DecodeString(amazonKeyID)
	if err != nil {
		return err
	}
	fireDER, err := x509.CreateCertificate(rand.Reader, &x509.Certificate{
		SerialNumber: fireSerial,
		Subject:      pkix.Name{Country: []string{"US"}, Organization: []string{"Greybox"}, CommonName: "firmament.greybox.aviary.cloud"},
		NotBefore:    notBefore, NotAfter: notAfter,
		BasicConstraintsValid: true,
		DNSNames:              []string{"firmament.greybox.aviary.cloud", "firmament.prod.greybox.sixfoot.live"},
		IPAddresses:           []net.IP{loopback},
		SubjectKeyId:          keyID(&fireKey.PublicKey),
	}, &x509.Certificate{
		RawSubject:   mustMarshalName(pkix.Name{Country: []string{"US"}, Organization: []string{"Amazon"}, CommonName: "Amazon RSA 2048 M01"}),
		SubjectKeyId: amazon,
	}, &fireKey.PublicKey, fireKey)
	if err != nil {
		return err
	}

	for _, f := range []struct {
		path, kind string
		der        []byte
	}{
		{p.ServerKey, "RSA PRIVATE KEY", x509.MarshalPKCS1PrivateKey(serverKey)},
		{p.FirmamentKey, "RSA PRIVATE KEY", x509.MarshalPKCS1PrivateKey(fireKey)},
		{p.ServerCert, "CERTIFICATE", serverDER},
		{p.FirmamentCert, "CERTIFICATE", fireDER},
		{p.CACert, "CERTIFICATE", caDER},
	} {
		if err := os.WriteFile(f.path, pem.EncodeToMemory(&pem.Block{Type: f.kind, Bytes: f.der}), 0o600); err != nil {
			return err
		}
	}
	return nil
}

func mustMarshalName(name pkix.Name) []byte {
	der, err := asn1.Marshal(name.ToRDNSequence())
	if err != nil {
		panic(err)
	}
	return der
}

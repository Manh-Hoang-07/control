package main

import (
	"crypto/hmac"
	"crypto/sha1"
	"encoding/base64"
	"encoding/json"
	"fmt"
	"net/http"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

func testHub(t *testing.T) *hub {
	t.Helper()
	return &hub{
		hosts:                map[string]*peer{},
		sessions:             map[string]*session{},
		accountSessions:      map[[32]byte]accountSession{},
		pairCodes:            map[string]accountPairCode{},
		attempts:             map[string][]time.Time{},
		registrationAttempts: map[string][]time.Time{},
		hostKeys:             map[string]string{},
		accounts:             newAccountStore(),
		registryPath:         filepath.Join(t.TempDir(), "data", "hosts.json"),
		accountStorePath:     filepath.Join(t.TempDir(), "data", "accounts.json"),
	}
}

func TestRegisterPersistsPerHostKey(t *testing.T) {
	h := testHub(t)
	key := strings.Repeat("a", 64)
	invalid := &peer{out: make(chan []byte, 1), sessions: map[string]*session{}}

	h.handle(invalid, msg{"type": "register", "id": "123456789", "key": "not-a-key"})
	if invalid.role != "rejected" {
		t.Fatalf("Host with an invalid key has role %q, want rejected", invalid.role)
	}

	p := &peer{out: make(chan []byte, 1), sessions: map[string]*session{}}
	h.handle(p, msg{"type": "register", "id": "123456789", "key": key})
	if p.role != "host" {
		t.Fatal("Host with a new per-device key was not registered")
	}
	if !idPattern.MatchString(p.hostID) || p.hostID == "123456789" {
		t.Fatalf("server should assign a new ID, got %q", p.hostID)
	}

	data, err := os.ReadFile(h.registryPath)
	if err != nil {
		t.Fatal(err)
	}
	if strings.Contains(string(data), key) {
		t.Fatal("registry must not contain the plaintext Host key")
	}

	hostKeys, err := loadHostRegistry(h.registryPath)
	if err != nil {
		t.Fatal(err)
	}
	restarted := testHub(t)
	restarted.hostKeys = hostKeys

	newHost := &peer{out: make(chan []byte, 1), sessions: map[string]*session{}}
	restarted.handle(newHost, msg{"type": "register", "id": p.hostID, "key": strings.Repeat("c", 64)})
	if newHost.role != "host" || newHost.hostID == p.hostID {
		t.Fatal("a new Host key should receive its own server-assigned ID")
	}

	reconnected := &peer{out: make(chan []byte, 1), sessions: map[string]*session{}}
	restarted.handle(reconnected, msg{"type": "register", "id": "987654321", "key": key})
	if reconnected.role != "host" || reconnected.hostID != p.hostID {
		t.Fatal("the registered Host key should retain its server-assigned ID after restart")
	}

	secondHost := &peer{out: make(chan []byte, 1), sessions: map[string]*session{}}
	restarted.handle(secondHost, msg{"type": "register", "id": p.hostID, "key": strings.Repeat("d", 64)})
	if secondHost.role != "host" || secondHost.hostID == p.hostID || secondHost.hostID == newHost.hostID {
		t.Fatal("server should persist additional Host registrations")
	}
}

func TestAllowPrunesStaleIPEntries(t *testing.T) {
	h := testHub(t)
	h.lastAttemptCleanup = time.Now().Add(-2 * time.Minute)
	h.attempts["stale"] = []time.Time{time.Now().Add(-2 * time.Minute)}
	h.registrationAttempts["stale"] = []time.Time{time.Now().Add(-2 * time.Minute)}

	if !h.allow("fresh") {
		t.Fatal("first request from a fresh IP should be allowed")
	}
	if _, ok := h.attempts["stale"]; ok {
		t.Fatal("stale IP entry was not pruned")
	}
	if _, ok := h.registrationAttempts["stale"]; ok {
		t.Fatal("stale Host registration entry was not pruned")
	}
}

func TestHostRegistrationRateLimit(t *testing.T) {
	h := testHub(t)
	for i := 0; i < maxHostRegistrationsPerMinute; i++ {
		if !h.allowHostRegistration("192.0.2.10") {
			t.Fatalf("registration attempt %d should be allowed", i+1)
		}
	}
	if h.allowHostRegistration("192.0.2.10") {
		t.Fatal("registration rate limit should reject the next attempt")
	}
}

func TestClientIPUsesForwardedHeaderOnlyForTrustedProxy(t *testing.T) {
	proxies, err := parseTrustedProxies("127.0.0.1/32")
	if err != nil {
		t.Fatal(err)
	}

	request := &http.Request{RemoteAddr: "127.0.0.1:8080", Header: http.Header{}}
	request.Header.Set("X-Forwarded-For", "198.51.100.10")
	if got := clientIP(request, proxies); got != "198.51.100.10" {
		t.Fatalf("trusted proxy client IP = %q, want 198.51.100.10", got)
	}

	request.RemoteAddr = "192.0.2.5:8080"
	request.Header.Set("X-Forwarded-For", "198.51.100.10")
	if got := clientIP(request, proxies); got != "192.0.2.5" {
		t.Fatalf("untrusted forwarded header changed client IP to %q", got)
	}

	if _, err := parseTrustedProxies("not-a-cidr"); err == nil {
		t.Fatal("invalid proxy CIDR should be rejected")
	}
}

func TestTurnRESTCredentialMatchesCoturnFormat(t *testing.T) {
	secret := strings.Repeat("s", 32)
	expiry := time.Unix(1_900_000_000, 0)
	username, credential := turnRESTCredential(secret, expiry, "remotedesk")
	expectedUsername := fmt.Sprintf("%d:remotedesk", expiry.Unix())

	mac := hmac.New(sha1.New, []byte(secret))
	_, _ = mac.Write([]byte(expectedUsername))
	expectedCredential := base64.StdEncoding.EncodeToString(mac.Sum(nil))
	if username != expectedUsername || credential != expectedCredential {
		t.Fatal("TURN REST credential does not match coturn's shared-secret format")
	}
}

func TestSessionICEIncludesTemporaryTurnCredentials(t *testing.T) {
	h := testHub(t)
	h.ice = []msg{{"urls": "stun:stun.example.test:3478"}}
	h.turnURL = "turn:turn.example.test:3478?transport=udp"
	h.turnSecret = strings.Repeat("s", 32)

	servers := h.iceServersForSession()
	if len(servers) != 2 {
		t.Fatalf("got %d ICE servers, want STUN and TURN", len(servers))
	}
	if servers[1]["urls"] != h.turnURL {
		t.Fatalf("got TURN URL %v, want %s", servers[1]["urls"], h.turnURL)
	}
	username, ok := servers[1]["username"].(string)
	if !ok || !strings.HasSuffix(username, ":remotedesk") {
		t.Fatalf("unexpected TURN username %v", servers[1]["username"])
	}
	if _, ok := servers[1]["credential"].(string); !ok {
		t.Fatal("TURN credential is missing")
	}
}

func TestHostAndViewerReceiveSameSessionICE(t *testing.T) {
	h := testHub(t)
	h.ice = []msg{{"urls": "stun:stun.example.test:3478"}}
	h.turnURL = "turn:turn.example.test:3478?transport=udp"
	h.turnSecret = strings.Repeat("s", 32)

	host := &peer{role: "host", hostID: "123456789", out: make(chan []byte, 2), sessions: map[string]*session{}}
	viewer := &peer{ip: "192.0.2.1", out: make(chan []byte, 2), sessions: map[string]*session{}}
	h.hosts[host.hostID] = host

	h.handle(viewer, msg{"type": "connect", "id": host.hostID, "password": "pw"})
	var connect msg
	if err := json.Unmarshal(<-host.out, &connect); err != nil {
		t.Fatal(err)
	}
	sid := connect["session"].(string)
	h.handle(host, msg{"type": "accept", "session": sid})
	var accepted msg
	if err := json.Unmarshal(<-viewer.out, &accepted); err != nil {
		t.Fatal(err)
	}

	hostICE, err := json.Marshal(connect["iceServers"])
	if err != nil {
		t.Fatal(err)
	}
	viewerICE, err := json.Marshal(accepted["iceServers"])
	if err != nil {
		t.Fatal(err)
	}
	if string(hostICE) != string(viewerICE) {
		t.Fatal("Host and Viewer received different ICE configuration")
	}
}

func TestAccountActionsDoNotShareIPLimit(t *testing.T) {
	h := &hub{attempts: map[string][]time.Time{}}
	for i := 0; i < maxAttemptsPerMinute+5; i++ {
		if !h.allowAccountAction("acc") {
			t.Fatalf("account action %d should be allowed", i+1)
		}
	}
	for i := 0; i < maxAttemptsPerMinute; i++ {
		h.allow("192.0.2.1")
	}
	if !h.allowAccountAction("acc") {
		t.Fatal("exhausting the per-IP limit must not block signed-in account actions")
	}
}

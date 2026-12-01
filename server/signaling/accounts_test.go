package main

import (
	"crypto/tls"
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

func accountRequest(h *hub, method, path, body, token string) *httptest.ResponseRecorder {
	request := httptest.NewRequest(method, path, strings.NewReader(body))
	request.TLS = &tls.ConnectionState{}
	request.RemoteAddr = "192.0.2.10:12345"
	if token != "" {
		request.Header.Set("Authorization", "Bearer "+token)
	}
	response := httptest.NewRecorder()
	h.handleAuthAPI(response, request)
	return response
}

func TestAccountRegisterPersistsPasswordHashAndReturnsSession(t *testing.T) {
	h := testHub(t)
	password := "correct horse battery staple"
	response := accountRequest(h, http.MethodPost, "/api/auth/register",
		`{"email":"Owner@Example.test","password":"`+password+`"}`, "")
	if response.Code != http.StatusCreated {
		t.Fatalf("register status = %d, want %d: %s", response.Code, http.StatusCreated, response.Body.String())
	}

	var result struct {
		Token   string `json:"token"`
		Account struct {
			ID    string `json:"id"`
			Email string `json:"email"`
		} `json:"account"`
	}
	if err := json.Unmarshal(response.Body.Bytes(), &result); err != nil {
		t.Fatal(err)
	}
	if result.Token == "" || result.Account.ID == "" || result.Account.Email != "owner@example.test" {
		t.Fatalf("unexpected registration response: %+v", result)
	}

	data, err := os.ReadFile(filepath.Clean(h.accountStorePath))
	if err != nil {
		t.Fatal(err)
	}
	if strings.Contains(string(data), password) {
		t.Fatal("account store contains the plaintext password")
	}

	me := accountRequest(h, http.MethodGet, "/api/auth/me", "", result.Token)
	if me.Code != http.StatusOK {
		t.Fatalf("authenticated profile status = %d, want %d", me.Code, http.StatusOK)
	}

	restartedStore, err := loadAccountStore(h.accountStorePath)
	if err != nil {
		t.Fatal(err)
	}
	if !verifyAccountPassword(restartedStore.Accounts["owner@example.test"].PasswordHash, password) {
		t.Fatal("persisted password hash does not verify")
	}
}

func TestAccountLoginAndLogout(t *testing.T) {
	h := testHub(t)
	register := accountRequest(h, http.MethodPost, "/api/auth/register",
		`{"email":"person@example.test","password":"correct horse battery staple"}`, "")
	if register.Code != http.StatusCreated {
		t.Fatalf("register status = %d, want %d", register.Code, http.StatusCreated)
	}
	login := accountRequest(h, http.MethodPost, "/api/auth/login",
		`{"email":"PERSON@example.test","password":"correct horse battery staple"}`, "")
	if login.Code != http.StatusOK {
		t.Fatalf("login status = %d, want %d", login.Code, http.StatusOK)
	}
	var result struct {
		Token string `json:"token"`
	}
	if err := json.Unmarshal(login.Body.Bytes(), &result); err != nil {
		t.Fatal(err)
	}
	if result.Token == "" {
		t.Fatal("login did not return a bearer token")
	}
	pair := accountRequest(h, http.MethodPost, "/api/devices/pair-code", "", result.Token)
	if pair.Code != http.StatusCreated || len(h.pairCodes) != 1 {
		t.Fatalf("pair code before logout: status=%d active=%d", pair.Code, len(h.pairCodes))
	}
	logout := accountRequest(h, http.MethodPost, "/api/auth/logout", "", result.Token)
	if logout.Code != http.StatusNoContent {
		t.Fatalf("logout status = %d, want %d", logout.Code, http.StatusNoContent)
	}
	if len(h.pairCodes) != 0 {
		t.Fatal("logout did not revoke unused pair codes")
	}
	me := accountRequest(h, http.MethodGet, "/api/auth/me", "", result.Token)
	if me.Code != http.StatusUnauthorized {
		t.Fatalf("profile after logout status = %d, want %d", me.Code, http.StatusUnauthorized)
	}
}

func TestPairedHostIsVisibleAndOnlyAccountOwnerCanConnect(t *testing.T) {
	h := testHub(t)
	register := accountRequest(h, http.MethodPost, "/api/auth/register",
		`{"email":"owner@example.test","password":"correct horse battery staple"}`, "")
	if register.Code != http.StatusCreated {
		t.Fatalf("register status = %d, want %d", register.Code, http.StatusCreated)
	}
	var auth struct {
		Token   string `json:"token"`
		Account struct {
			ID string `json:"id"`
		} `json:"account"`
	}
	if err := json.Unmarshal(register.Body.Bytes(), &auth); err != nil {
		t.Fatal(err)
	}

	pairResponse := accountRequest(h, http.MethodPost, "/api/devices/pair-code", "", auth.Token)
	if pairResponse.Code != http.StatusCreated {
		t.Fatalf("pair-code status = %d, want %d: %s", pairResponse.Code, http.StatusCreated, pairResponse.Body.String())
	}
	var pair struct {
		Code string `json:"code"`
	}
	if err := json.Unmarshal(pairResponse.Body.Bytes(), &pair); err != nil {
		t.Fatal(err)
	}
	if len(pair.Code) != 8 {
		t.Fatalf("pair code length = %d, want 8", len(pair.Code))
	}

	insecureHost := &peer{out: make(chan []byte, 1), sessions: map[string]*session{}}
	h.handle(insecureHost, msg{"type": "register", "key": strings.Repeat("a", 64), "pairCode": pair.Code})
	if insecureHost.role != "rejected" {
		t.Fatal("Host pairing over an insecure transport was accepted")
	}

	host := &peer{out: make(chan []byte, 2), sessions: map[string]*session{}, secureTransport: true}
	h.handle(host, msg{"type": "register", "key": strings.Repeat("b", 64), "pairCode": pair.Code})
	if host.role != "host" {
		t.Fatal("Host with a valid pair code was not registered")
	}
	if device := h.accounts.Devices[host.hostID]; device.OwnerID != auth.Account.ID {
		t.Fatalf("paired device owner = %q, want %q", device.OwnerID, auth.Account.ID)
	}
	persisted, err := loadAccountStore(h.accountStorePath)
	if err != nil {
		t.Fatal(err)
	}
	if device := persisted.Devices[host.hostID]; device.OwnerID != auth.Account.ID {
		t.Fatalf("persisted device owner = %q, want %q", device.OwnerID, auth.Account.ID)
	}
	<-host.out

	replay := &peer{out: make(chan []byte, 1), sessions: map[string]*session{}}
	h.handle(replay, msg{"type": "register", "key": strings.Repeat("c", 64), "pairCode": pair.Code})
	if replay.role != "rejected" {
		t.Fatalf("replayed pair code registered Host with role %q", replay.role)
	}

	delete(h.hosts, host.hostID)
	recoveredHost := &peer{out: make(chan []byte, 2), sessions: map[string]*session{}, secureTransport: true}
	h.handle(recoveredHost, msg{"type": "register", "key": strings.Repeat("b", 64), "pairCode": pair.Code})
	if recoveredHost.role != "host" || recoveredHost.hostID != host.hostID {
		t.Fatal("paired Host did not recover when the first registration response was lost")
	}
	host = recoveredHost
	<-host.out

	devices := accountRequest(h, http.MethodGet, "/api/devices", "", auth.Token)
	if devices.Code != http.StatusOK || !strings.Contains(devices.Body.String(), host.hostID) {
		t.Fatalf("device list response = %d %s", devices.Code, devices.Body.String())
	}

	viewer := &peer{out: make(chan []byte, 2), secureTransport: true}
	h.handle(viewer, msg{"type": "authenticate", "token": auth.Token})
	if viewer.accountID != auth.Account.ID {
		t.Fatal("valid account token was not accepted over signaling")
	}
	h.handle(viewer, msg{"type": "connect", "id": host.hostID})
	if viewer.role != "viewer" {
		t.Fatalf("owner connection role = %q, want viewer", viewer.role)
	}
	var connectMessage msg
	if err := json.Unmarshal(<-host.out, &connectMessage); err != nil {
		t.Fatal(err)
	}
	if connectMessage["accountAuthorized"] != true {
		t.Fatal("Host was not given the account authorization assertion")
	}

	unauthorized := &peer{out: make(chan []byte, 1), accountID: "different-account", accountTokenHash: viewer.accountTokenHash}
	h.handle(unauthorized, msg{"type": "connect", "id": host.hostID})
	if unauthorized.role != "" {
		t.Fatalf("non-owner connection role = %q, want unchanged", unauthorized.role)
	}
	var rejection msg
	if err := json.Unmarshal(<-unauthorized.out, &rejection); err != nil {
		t.Fatal(err)
	}
	if rejection["reason"] != "unauthorized" {
		t.Fatalf("non-owner rejection = %v, want unauthorized", rejection["reason"])
	}
}

func TestAccountLoginRejectsWrongPasswordAndInsecureTransport(t *testing.T) {
	h := testHub(t)
	register := accountRequest(h, http.MethodPost, "/api/auth/register",
		`{"email":"person@example.test","password":"correct horse battery staple"}`, "")
	if register.Code != http.StatusCreated {
		t.Fatalf("register status = %d, want %d", register.Code, http.StatusCreated)
	}
	wrong := accountRequest(h, http.MethodPost, "/api/auth/login",
		`{"email":"person@example.test","password":"incorrect password value"}`, "")
	if wrong.Code != http.StatusUnauthorized {
		t.Fatalf("wrong-password status = %d, want %d", wrong.Code, http.StatusUnauthorized)
	}

	request := httptest.NewRequest(http.MethodPost, "/api/auth/login", strings.NewReader(`{}`))
	response := httptest.NewRecorder()
	h.handleAuthAPI(response, request)
	if response.Code != http.StatusUpgradeRequired {
		t.Fatalf("insecure transport status = %d, want %d", response.Code, http.StatusUpgradeRequired)
	}
}

func TestSignalingAccountAuthenticationRequiresSecureTransport(t *testing.T) {
	h := testHub(t)
	viewer := &peer{out: make(chan []byte, 1)}
	h.handle(viewer, msg{"type": "authenticate", "token": "not-a-token"})
	var response msg
	if err := json.Unmarshal(<-viewer.out, &response); err != nil {
		t.Fatal(err)
	}
	if response["reason"] != "https-required" {
		t.Fatalf("insecure signaling authentication reason = %v, want https-required", response["reason"])
	}
}

func TestSQLitePersistenceChangePasswordAndDeviceManagement(t *testing.T) {
	dir := t.TempDir()
	dbPath := filepath.Join(dir, "remotedesk.db")
	dbStore, err := openSQLiteStore(dbPath, "", "")
	if err != nil {
		t.Fatal(err)
	}
	defer dbStore.Close()
	hostKeys, accounts, sessions, err := dbStore.loadAll()
	if err != nil {
		t.Fatal(err)
	}
	h := &hub{
		hosts:                map[string]*peer{},
		sessions:             map[string]*session{},
		accountSessions:      sessions,
		pairCodes:            map[string]accountPairCode{},
		attempts:             map[string][]time.Time{},
		registrationAttempts: map[string][]time.Time{},
		accountAttempts:      map[string][]time.Time{},
		hostKeys:             hostKeys,
		accounts:             accounts,
		db:                   dbStore,
	}

	reg := accountRequest(h, http.MethodPost, "/api/auth/register",
		`{"email":"user@example.test","password":"old password 1234"}`, "")
	if reg.Code != http.StatusCreated {
		t.Fatalf("register = %d, want 201", reg.Code)
	}
	var regRes struct {
		Token string `json:"token"`
	}
	if err := json.Unmarshal(reg.Body.Bytes(), &regRes); err != nil {
		t.Fatal(err)
	}

	// Host claims account directly via email/password + computer name.
	hostPeer := &peer{out: make(chan []byte, 4), secureTransport: true, sessions: map[string]*session{}}
	h.handle(hostPeer, msg{
		"type":            "register",
		"key":             strings.Repeat("b", 64),
		"name":            "LAPTOP-HOANG",
		"accountEmail":    "user@example.test",
		"accountPassword": "old password 1234",
	})
	if hostPeer.role != "host" || hostPeer.hostID == "" {
		t.Fatalf("direct host claim failed: role=%q id=%q", hostPeer.role, hostPeer.hostID)
	}

	// Change password.
	chg := accountRequest(h, http.MethodPost, "/api/auth/change-password",
		`{"currentPassword":"old password 1234","newPassword":"new password 5678"}`, regRes.Token)
	if chg.Code != http.StatusNoContent {
		t.Fatalf("change-password = %d, want 204: %s", chg.Code, chg.Body.String())
	}

	// Rename device.
	ren := accountRequest(h, http.MethodPatch, "/api/devices/"+hostPeer.hostID,
		`{"name":"PC Van Phong"}`, regRes.Token)
	if ren.Code != http.StatusOK {
		t.Fatalf("rename device = %d, want 200: %s", ren.Code, ren.Body.String())
	}

	// Re-open SQLite to verify persistence of sessions, new password, and device name.
	_ = dbStore.Close()
	dbStore2, err := openSQLiteStore(dbPath, "", "")
	if err != nil {
		t.Fatal(err)
	}
	defer dbStore2.Close()
	hk2, acc2, sess2, err := dbStore2.loadAll()
	if err != nil {
		t.Fatal(err)
	}
	h2 := &hub{
		hosts:                map[string]*peer{},
		sessions:             map[string]*session{},
		accountSessions:      sess2,
		pairCodes:            map[string]accountPairCode{},
		attempts:             map[string][]time.Time{},
		registrationAttempts: map[string][]time.Time{},
		accountAttempts:      map[string][]time.Time{},
		hostKeys:             hk2,
		accounts:             acc2,
		db:                   dbStore2,
	}
	me := accountRequest(h2, http.MethodGet, "/api/auth/me", "", regRes.Token)
	if me.Code != http.StatusOK {
		t.Fatalf("session lost after restart: %d", me.Code)
	}
	devs := accountRequest(h2, http.MethodGet, "/api/devices", "", regRes.Token)
	if devs.Code != http.StatusOK || !strings.Contains(devs.Body.String(), "PC Van Phong") {
		t.Fatalf("devices after restart = %d %s", devs.Code, devs.Body.String())
	}
	del := accountRequest(h2, http.MethodDelete, "/api/devices/"+hostPeer.hostID, "", regRes.Token)
	if del.Code != http.StatusNoContent {
		t.Fatalf("delete device = %d, want 204", del.Code)
	}
}

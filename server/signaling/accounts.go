package main

import (
	"bytes"
	"crypto/pbkdf2"
	"crypto/rand"
	"crypto/sha256"
	"crypto/subtle"
	"encoding/base64"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log"
	"math/big"
	"net"
	"net/http"
	"net/mail"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"time"
)

const (
	pairCodeTTL        = 10 * time.Minute
	passwordIterations = 310_000
	minPasswordBytes   = 12
	maxPasswordBytes   = 1024
	maxAuthBodyBytes   = 16 * 1024
)

type accountRecord struct {
	ID           string    `json:"id"`
	Email        string    `json:"email"`
	PasswordHash string    `json:"passwordHash"`
	CreatedAt    time.Time `json:"createdAt"`
}

type accountStore struct {
	Accounts map[string]accountRecord `json:"accounts"`
	Devices  map[string]accountDevice `json:"devices"`
}

type accountDevice struct {
	ID       string    `json:"id"`
	OwnerID  string    `json:"ownerId"`
	Name     string    `json:"name,omitempty"`
	PairedAt time.Time `json:"pairedAt"`
}

type accountPairCode struct {
	AccountID string
	ExpiresAt time.Time
}

type accountSession struct {
	AccountID string
	Email     string
	ExpiresAt time.Time
}

func newAccountStore() accountStore {
	return accountStore{
		Accounts: map[string]accountRecord{},
		Devices:  map[string]accountDevice{},
	}
}

func loadAccountStore(path string) (accountStore, error) {
	data, err := os.ReadFile(path)
	if os.IsNotExist(err) {
		return newAccountStore(), nil
	}
	if err != nil {
		return accountStore{}, fmt.Errorf("read account store: %w", err)
	}

	var store accountStore
	if err := json.Unmarshal(data, &store); err != nil {
		return accountStore{}, fmt.Errorf("parse account store: %w", err)
	}
	if store.Accounts == nil {
		store.Accounts = map[string]accountRecord{}
	}
	if store.Devices == nil {
		store.Devices = map[string]accountDevice{}
	}
	accountIDs := make(map[string]struct{}, len(store.Accounts))
	for email, account := range store.Accounts {
		if email != account.Email || account.ID == "" || account.PasswordHash == "" {
			return accountStore{}, fmt.Errorf("invalid account store entry for %q", email)
		}
		if _, exists := accountIDs[account.ID]; exists {
			return accountStore{}, fmt.Errorf("duplicate account ID %q", account.ID)
		}
		accountIDs[account.ID] = struct{}{}
	}
	for id, device := range store.Devices {
		if id == "" || device.ID != id || device.OwnerID == "" {
			return accountStore{}, fmt.Errorf("invalid device store entry for %q", id)
		}
		if _, exists := accountIDs[device.OwnerID]; !exists {
			return accountStore{}, fmt.Errorf("device %q refers to a missing account", id)
		}
	}
	return store, nil
}

func saveAccountStore(path string, store accountStore) error {
	data, err := json.MarshalIndent(store, "", "  ")
	if err != nil {
		return fmt.Errorf("encode account store: %w", err)
	}
	if err := os.MkdirAll(filepath.Dir(path), 0700); err != nil {
		return fmt.Errorf("create account store directory: %w", err)
	}
	tempPath := path + ".tmp-" + randomHex(8)
	if err := os.WriteFile(tempPath, data, 0600); err != nil {
		return fmt.Errorf("write temporary account store: %w", err)
	}
	if err := os.Rename(tempPath, path); err != nil {
		_ = os.Remove(tempPath)
		return fmt.Errorf("replace account store: %w", err)
	}
	return nil
}

func normalizeAccountEmail(email string) (string, bool) {
	email = strings.ToLower(strings.TrimSpace(email))
	address, err := mail.ParseAddress(email)
	if err != nil || address.Address != email || len(email) > 254 {
		return "", false
	}
	return email, true
}

func hashAccountPassword(password string) (string, error) {
	salt := make([]byte, 16)
	if _, err := rand.Read(salt); err != nil {
		return "", fmt.Errorf("generate password salt: %w", err)
	}
	key, err := pbkdf2.Key(sha256.New, password, salt, passwordIterations, 32)
	if err != nil {
		return "", fmt.Errorf("derive account password hash: %w", err)
	}
	return fmt.Sprintf("pbkdf2-sha256$%d$%s$%s",
		passwordIterations,
		base64.RawStdEncoding.EncodeToString(salt),
		base64.RawStdEncoding.EncodeToString(key)), nil
}

func verifyAccountPassword(encoded, password string) bool {
	parts := strings.Split(encoded, "$")
	if len(parts) != 4 || parts[0] != "pbkdf2-sha256" {
		return false
	}
	iterations, err := strconv.Atoi(parts[1])
	if err != nil || iterations < 100_000 || iterations > 2_000_000 {
		return false
	}
	salt, err := base64.RawStdEncoding.DecodeString(parts[2])
	if err != nil || len(salt) != 16 {
		return false
	}
	expected, err := base64.RawStdEncoding.DecodeString(parts[3])
	if err != nil || len(expected) != 32 {
		return false
	}
	actual, err := pbkdf2.Key(sha256.New, password, salt, iterations, len(expected))
	if err != nil {
		return false
	}
	return subtle.ConstantTimeCompare(actual, expected) == 1
}

func (h *hub) handleAuthAPI(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("Cache-Control", "no-store")
	if !h.isSecureRequest(r) {
		writeAuthError(w, http.StatusUpgradeRequired, "https-required")
		return
	}

	path := strings.TrimSuffix(r.URL.Path, "/")
	switch {
	case path == "/api/auth/register":
		h.handleAccountRegister(w, r)
	case path == "/api/auth/login":
		h.handleAccountLogin(w, r)
	case path == "/api/auth/logout":
		h.handleAccountLogout(w, r)
	case path == "/api/auth/me":
		h.handleAccountMe(w, r)
	case path == "/api/auth/change-password":
		h.handleAccountChangePassword(w, r)
	case path == "/api/devices":
		h.handleAccountDevices(w, r)
	case path == "/api/devices/pair-code":
		h.handleCreatePairCode(w, r)
	case strings.HasPrefix(path, "/api/devices/"):
		deviceID := strings.TrimPrefix(path, "/api/devices/")
		h.handleAccountDeviceItem(w, r, deviceID)
	default:
		writeAuthError(w, http.StatusNotFound, "not-found")
	}
}

func (h *hub) isSecureRequest(r *http.Request) bool {
	if r.TLS != nil {
		return true
	}
	host, _, err := net.SplitHostPort(r.RemoteAddr)
	if err != nil {
		host = r.RemoteAddr
	}
	remoteIP := net.ParseIP(host)
	if remoteIP == nil {
		return false
	}
	for _, proxy := range h.trustedProxies {
		if proxy.Contains(remoteIP) {
			return strings.EqualFold(strings.TrimSpace(r.Header.Get("X-Forwarded-Proto")), "https")
		}
	}
	return false
}

func (h *hub) allowAccountAttempt(r *http.Request) bool {
	h.mu.Lock()
	defer h.mu.Unlock()
	return h.allow(clientIP(r, h.trustedProxies))
}

func decodeAuthRequest(w http.ResponseWriter, r *http.Request, target any) bool {
	r.Body = http.MaxBytesReader(w, r.Body, maxAuthBodyBytes)
	decoder := json.NewDecoder(r.Body)
	decoder.DisallowUnknownFields()
	if err := decoder.Decode(target); err != nil {
		writeAuthError(w, http.StatusBadRequest, "invalid-request")
		return false
	}
	if err := decoder.Decode(&struct{}{}); !errors.Is(err, io.EOF) {
		writeAuthError(w, http.StatusBadRequest, "invalid-request")
		return false
	}
	return true
}

func (h *hub) handleAccountRegister(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodPost {
		w.Header().Set("Allow", http.MethodPost)
		writeAuthError(w, http.StatusMethodNotAllowed, "method-not-allowed")
		return
	}
	if !h.allowAccountAttempt(r) {
		writeAuthError(w, http.StatusTooManyRequests, "rate-limited")
		return
	}
	var input struct {
		Email    string `json:"email"`
		Password string `json:"password"`
	}
	if !decodeAuthRequest(w, r, &input) {
		return
	}
	email, ok := normalizeAccountEmail(input.Email)
	if !ok || len(input.Password) < minPasswordBytes || len(input.Password) > maxPasswordBytes {
		writeAuthError(w, http.StatusBadRequest, "invalid-credentials")
		return
	}
	passwordHash, err := hashAccountPassword(input.Password)
	if err != nil {
		log.Printf("cannot hash account password: %v", err)
		writeAuthError(w, http.StatusInternalServerError, "internal-error")
		return
	}
	idBytes := make([]byte, 16)
	if _, err := rand.Read(idBytes); err != nil {
		log.Printf("cannot generate account ID: %v", err)
		writeAuthError(w, http.StatusInternalServerError, "internal-error")
		return
	}
	token, tokenHash, expiresAt, err := newAccountToken()
	if err != nil {
		log.Printf("cannot generate account session: %v", err)
		writeAuthError(w, http.StatusInternalServerError, "internal-error")
		return
	}

	h.mu.Lock()
	if h.accounts.Accounts == nil {
		h.accounts = newAccountStore()
	}
	if _, exists := h.accounts.Accounts[email]; exists {
		h.mu.Unlock()
		writeAuthError(w, http.StatusConflict, "account-exists")
		return
	}
	record := accountRecord{
		ID:           base64.RawURLEncoding.EncodeToString(idBytes),
		Email:        email,
		PasswordHash: passwordHash,
		CreatedAt:    time.Now().UTC(),
	}
	h.accounts.Accounts[email] = record
	if err := h.persistNewAccountLocked(record); err != nil {
		delete(h.accounts.Accounts, email)
		h.mu.Unlock()
		log.Printf("cannot persist account: %v", err)
		writeAuthError(w, http.StatusInternalServerError, "internal-error")
		return
	}
	sess := accountSession{AccountID: record.ID, Email: email, ExpiresAt: expiresAt}
	if h.db != nil {
		if err := h.db.saveSession(tokenHash, sess); err != nil {
			h.mu.Unlock()
			log.Printf("cannot persist session: %v", err)
			writeAuthError(w, http.StatusInternalServerError, "internal-error")
			return
		}
	}
	h.accountSessions[tokenHash] = sess
	h.mu.Unlock()

	writeJSON(w, http.StatusCreated, map[string]any{
		"token":     token,
		"expiresAt": expiresAt,
		"account":   map[string]string{"id": record.ID, "email": record.Email},
	})
}

func (h *hub) handleAccountLogin(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodPost {
		w.Header().Set("Allow", http.MethodPost)
		writeAuthError(w, http.StatusMethodNotAllowed, "method-not-allowed")
		return
	}
	if !h.allowAccountAttempt(r) {
		writeAuthError(w, http.StatusTooManyRequests, "rate-limited")
		return
	}
	var input struct {
		Email    string `json:"email"`
		Password string `json:"password"`
	}
	if !decodeAuthRequest(w, r, &input) {
		return
	}
	email, validEmail := normalizeAccountEmail(input.Email)
	if len(input.Password) > maxPasswordBytes {
		writeAuthError(w, http.StatusUnauthorized, "invalid-credentials")
		return
	}

	h.mu.Lock()
	record, found := h.accounts.Accounts[email]
	h.mu.Unlock()
	passwordHash := record.PasswordHash
	if !validEmail || !found {
		passwordHash = dummyAccountPasswordHash
	}
	if !verifyAccountPassword(passwordHash, input.Password) || !validEmail || !found {
		writeAuthError(w, http.StatusUnauthorized, "invalid-credentials")
		return
	}

	token, tokenHash, expiresAt, err := newAccountToken()
	if err != nil {
		log.Printf("cannot generate account session: %v", err)
		writeAuthError(w, http.StatusInternalServerError, "internal-error")
		return
	}
	sess := accountSession{AccountID: record.ID, Email: record.Email, ExpiresAt: expiresAt}
	h.mu.Lock()
	if h.db != nil {
		if err := h.db.saveSession(tokenHash, sess); err != nil {
			h.mu.Unlock()
			log.Printf("cannot persist account session: %v", err)
			writeAuthError(w, http.StatusInternalServerError, "internal-error")
			return
		}
	}
	h.accountSessions[tokenHash] = sess
	h.mu.Unlock()
	writeJSON(w, http.StatusOK, map[string]any{
		"token":     token,
		"expiresAt": expiresAt,
		"account":   map[string]string{"id": record.ID, "email": record.Email},
	})
}

func (h *hub) handleAccountLogout(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodPost {
		w.Header().Set("Allow", http.MethodPost)
		writeAuthError(w, http.StatusMethodNotAllowed, "method-not-allowed")
		return
	}
	tokenHash, ok := accountTokenHash(r)
	if !ok {
		writeAuthError(w, http.StatusUnauthorized, "unauthorized")
		return
	}
	h.mu.Lock()
	if session, exists := h.accountSessions[tokenHash]; exists {
		for code, pair := range h.pairCodes {
			if pair.AccountID == session.AccountID {
				delete(h.pairCodes, code)
			}
		}
	}
	delete(h.accountSessions, tokenHash)
	if h.db != nil {
		_ = h.db.deleteSession(tokenHash)
	}
	h.mu.Unlock()
	w.WriteHeader(http.StatusNoContent)
}

func (h *hub) handleAccountMe(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodGet {
		w.Header().Set("Allow", http.MethodGet)
		writeAuthError(w, http.StatusMethodNotAllowed, "method-not-allowed")
		return
	}
	session, ok := h.accountSessionFromRequest(r)
	if !ok {
		writeAuthError(w, http.StatusUnauthorized, "unauthorized")
		return
	}
	writeJSON(w, http.StatusOK, map[string]string{"id": session.AccountID, "email": session.Email})
}

func (h *hub) handleAccountDevices(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodGet {
		w.Header().Set("Allow", http.MethodGet)
		writeAuthError(w, http.StatusMethodNotAllowed, "method-not-allowed")
		return
	}
	session, ok := h.accountSessionFromRequest(r)
	if !ok {
		writeAuthError(w, http.StatusUnauthorized, "unauthorized")
		return
	}
	h.mu.Lock()
	devices := make([]map[string]any, 0)
	for id, device := range h.accounts.Devices {
		if device.OwnerID != session.AccountID {
			continue
		}
		_, online := h.hosts[id]
		displayName := device.Name
		if displayName == "" {
			displayName = id
		}
		devices = append(devices, map[string]any{
			"id":     id,
			"name":   displayName,
			"online": online,
		})
	}
	h.mu.Unlock()
	writeJSON(w, http.StatusOK, map[string]any{"devices": devices})
}

func (h *hub) handleAccountChangePassword(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodPost {
		w.Header().Set("Allow", http.MethodPost)
		writeAuthError(w, http.StatusMethodNotAllowed, "method-not-allowed")
		return
	}
	tokenHash, ok := accountTokenHash(r)
	if !ok {
		writeAuthError(w, http.StatusUnauthorized, "unauthorized")
		return
	}
	h.mu.Lock()
	session, sessOK := h.accountSessionForHashLocked(tokenHash)
	if !sessOK {
		h.mu.Unlock()
		writeAuthError(w, http.StatusUnauthorized, "unauthorized")
		return
	}
	allowed := h.allowAccountAction(session.AccountID)
	record, found := h.accounts.Accounts[session.Email]
	h.mu.Unlock()
	if !allowed {
		writeAuthError(w, http.StatusTooManyRequests, "rate-limited")
		return
	}
	if !found {
		writeAuthError(w, http.StatusUnauthorized, "unauthorized")
		return
	}

	var input struct {
		CurrentPassword string `json:"currentPassword"`
		NewPassword     string `json:"newPassword"`
	}
	if !decodeAuthRequest(w, r, &input) {
		return
	}
	if len(input.NewPassword) < minPasswordBytes || len(input.NewPassword) > maxPasswordBytes {
		writeAuthError(w, http.StatusBadRequest, "invalid-new-password")
		return
	}
	if !verifyAccountPassword(record.PasswordHash, input.CurrentPassword) {
		writeAuthError(w, http.StatusUnauthorized, "invalid-credentials")
		return
	}
	newHash, err := hashAccountPassword(input.NewPassword)
	if err != nil {
		log.Printf("cannot hash new password: %v", err)
		writeAuthError(w, http.StatusInternalServerError, "internal-error")
		return
	}

	h.mu.Lock()
	record = h.accounts.Accounts[session.Email]
	oldHash := record.PasswordHash
	record.PasswordHash = newHash
	h.accounts.Accounts[session.Email] = record
	if err := h.persistPasswordLocked(record); err != nil {
		record.PasswordHash = oldHash
		h.accounts.Accounts[session.Email] = record
		h.mu.Unlock()
		log.Printf("cannot persist password change: %v", err)
		writeAuthError(w, http.StatusInternalServerError, "internal-error")
		return
	}
	for hash, sess := range h.accountSessions {
		if sess.AccountID == session.AccountID && hash != tokenHash {
			delete(h.accountSessions, hash)
		}
	}
	if h.db != nil {
		_ = h.db.deleteOtherSessions(session.AccountID, tokenHash)
	}
	h.mu.Unlock()
	w.WriteHeader(http.StatusNoContent)
}

func (h *hub) handleAccountDeviceItem(w http.ResponseWriter, r *http.Request, deviceID string) {
	if !idPattern.MatchString(deviceID) {
		writeAuthError(w, http.StatusNotFound, "not-found")
		return
	}
	session, ok := h.accountSessionFromRequest(r)
	if !ok {
		writeAuthError(w, http.StatusUnauthorized, "unauthorized")
		return
	}
	switch r.Method {
	case http.MethodPatch:
		var input struct {
			Name string `json:"name"`
		}
		if !decodeAuthRequest(w, r, &input) {
			return
		}
		name := sanitizeDeviceName(input.Name)
		if name == "" {
			writeAuthError(w, http.StatusBadRequest, "invalid-name")
			return
		}
		h.mu.Lock()
		device, exists := h.accounts.Devices[deviceID]
		if !exists || device.OwnerID != session.AccountID {
			h.mu.Unlock()
			writeAuthError(w, http.StatusNotFound, "not-found")
			return
		}
		oldName := device.Name
		device.Name = name
		h.accounts.Devices[deviceID] = device
		if err := h.persistDeviceRenameLocked(device); err != nil {
			device.Name = oldName
			h.accounts.Devices[deviceID] = device
			h.mu.Unlock()
			log.Printf("cannot rename device: %v", err)
			writeAuthError(w, http.StatusInternalServerError, "internal-error")
			return
		}
		_, online := h.hosts[deviceID]
		h.mu.Unlock()
		writeJSON(w, http.StatusOK, map[string]any{"id": device.ID, "name": device.Name, "online": online})

	case http.MethodDelete:
		h.mu.Lock()
		device, exists := h.accounts.Devices[deviceID]
		if !exists || device.OwnerID != session.AccountID {
			h.mu.Unlock()
			writeAuthError(w, http.StatusNotFound, "not-found")
			return
		}
		delete(h.accounts.Devices, deviceID)
		if err := h.persistDeviceDeleteLocked(deviceID, session.AccountID); err != nil {
			h.accounts.Devices[deviceID] = device
			h.mu.Unlock()
			log.Printf("cannot delete device: %v", err)
			writeAuthError(w, http.StatusInternalServerError, "internal-error")
			return
		}
		if host := h.hosts[deviceID]; host != nil {
			for _, s := range host.sessions {
				h.endSession(s, true, true)
			}
		}
		h.mu.Unlock()
		w.WriteHeader(http.StatusNoContent)

	default:
		w.Header().Set("Allow", http.MethodPatch+", "+http.MethodDelete)
		writeAuthError(w, http.StatusMethodNotAllowed, "method-not-allowed")
	}
}

func sanitizeDeviceName(raw string) string {
	raw = strings.TrimSpace(raw)
	if raw == "" {
		return ""
	}
	var b strings.Builder
	for _, r := range raw {
		if r < 32 || r == 127 {
			continue
		}
		b.WriteRune(r)
		if b.Len() >= 64 {
			break
		}
	}
	return strings.TrimSpace(b.String())
}

func (h *hub) persistNewAccountLocked(rec accountRecord) error {
	if h.db != nil {
		return h.db.insertAccount(rec)
	}
	return saveAccountStore(h.accountStorePath, h.accounts)
}

func (h *hub) persistPasswordLocked(rec accountRecord) error {
	if h.db != nil {
		return h.db.updateAccountPassword(rec.ID, rec.PasswordHash)
	}
	return saveAccountStore(h.accountStorePath, h.accounts)
}

func (h *hub) persistDeviceUpsertLocked(dev accountDevice) error {
	if h.db != nil {
		return h.db.upsertDevice(dev)
	}
	return saveAccountStore(h.accountStorePath, h.accounts)
}

func (h *hub) persistDeviceRenameLocked(dev accountDevice) error {
	if h.db != nil {
		return h.db.renameDevice(dev.ID, dev.OwnerID, dev.Name)
	}
	return saveAccountStore(h.accountStorePath, h.accounts)
}

func (h *hub) persistDeviceDeleteLocked(id, ownerID string) error {
	if h.db != nil {
		return h.db.deleteDevice(id, ownerID)
	}
	return saveAccountStore(h.accountStorePath, h.accounts)
}

func (h *hub) handleCreatePairCode(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodPost {
		w.Header().Set("Allow", http.MethodPost)
		writeAuthError(w, http.StatusMethodNotAllowed, "method-not-allowed")
		return
	}
	session, ok := h.accountSessionFromRequest(r)
	if !ok {
		writeAuthError(w, http.StatusUnauthorized, "unauthorized")
		return
	}
	h.mu.Lock()
	allowed := h.allowAccountAction(session.AccountID)
	h.mu.Unlock()
	if !allowed {
		writeAuthError(w, http.StatusTooManyRequests, "rate-limited")
		return
	}
	code, err := newPairCode()
	if err != nil {
		log.Printf("cannot generate Host pair code: %v", err)
		writeAuthError(w, http.StatusInternalServerError, "internal-error")
		return
	}
	expiresAt := time.Now().Add(pairCodeTTL).UTC()
	h.mu.Lock()
	for existing, pair := range h.pairCodes {
		if time.Now().After(pair.ExpiresAt) {
			delete(h.pairCodes, existing)
		}
	}
	for attempt := 0; attempt < 20; attempt++ {
		if _, exists := h.pairCodes[code]; !exists {
			break
		}
		code, err = newPairCode()
		if err != nil {
			h.mu.Unlock()
			log.Printf("cannot generate Host pair code: %v", err)
			writeAuthError(w, http.StatusInternalServerError, "internal-error")
			return
		}
	}
	if _, exists := h.pairCodes[code]; exists {
		h.mu.Unlock()
		writeAuthError(w, http.StatusServiceUnavailable, "pair-code-unavailable")
		return
	}
	h.pairCodes[code] = accountPairCode{AccountID: session.AccountID, ExpiresAt: expiresAt}
	h.mu.Unlock()
	writeJSON(w, http.StatusCreated, map[string]any{"code": code, "expiresAt": expiresAt})
}

func (h *hub) accountSessionFromRequest(r *http.Request) (accountSession, bool) {
	tokenHash, ok := accountTokenHash(r)
	if !ok {
		return accountSession{}, false
	}
	h.mu.Lock()
	defer h.mu.Unlock()
	return h.accountSessionForHashLocked(tokenHash)
}

func accountTokenHashString(token string) ([32]byte, bool) {
	tokenBytes, err := base64.RawURLEncoding.DecodeString(token)
	if err != nil || len(tokenBytes) != 32 {
		return [32]byte{}, false
	}
	return sha256.Sum256(tokenBytes), true
}

func (h *hub) accountSessionForHashLocked(tokenHash [32]byte) (accountSession, bool) {
	session, ok := h.accountSessions[tokenHash]
	if !ok {
		return accountSession{}, false
	}
	if !session.ExpiresAt.IsZero() && time.Now().After(session.ExpiresAt) {
		delete(h.accountSessions, tokenHash)
		return accountSession{}, false
	}
	return session, true
}

func accountTokenHash(r *http.Request) ([32]byte, bool) {
	const prefix = "Bearer "
	header := r.Header.Get("Authorization")
	if !strings.HasPrefix(header, prefix) {
		return [32]byte{}, false
	}
	return accountTokenHashString(strings.TrimPrefix(header, prefix))
}

func newAccountToken() (string, [32]byte, time.Time, error) {
	tokenBytes := make([]byte, 32)
	if _, err := rand.Read(tokenBytes); err != nil {
		return "", [32]byte{}, time.Time{}, fmt.Errorf("generate account token: %w", err)
	}
	token := base64.RawURLEncoding.EncodeToString(tokenBytes)
	return token, sha256.Sum256(tokenBytes), time.Time{}, nil
}

func newPairCode() (string, error) {
	value, err := rand.Int(rand.Reader, big.NewInt(100_000_000))
	if err != nil {
		return "", fmt.Errorf("generate Host pair code: %w", err)
	}
	return fmt.Sprintf("%08d", value.Int64()), nil
}

func writeAuthError(w http.ResponseWriter, status int, reason string) {
	writeJSON(w, status, map[string]string{"error": reason})
}

func writeJSON(w http.ResponseWriter, status int, value any) {
	var body bytes.Buffer
	if err := json.NewEncoder(&body).Encode(value); err != nil {
		http.Error(w, "internal error", http.StatusInternalServerError)
		return
	}
	w.Header().Set("Content-Type", "application/json")
	w.WriteHeader(status)
	_, _ = w.Write(body.Bytes())
}

var dummyAccountPasswordHash = func() string {
	encoded, err := hashAccountPassword("dummy-password-for-nonexistent-account")
	if err != nil {
		panic(err)
	}
	return encoded
}()

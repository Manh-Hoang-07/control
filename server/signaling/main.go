// RemoteDesk signaling server (Giai đoạn 0).
//
// Host đăng ký, Viewer xin kết nối, server chuyển tiếp SDP/ICE và quản lý quyền tài khoản.
// Video đi trực tiếp qua WebRTC; Host tự xác thực mật khẩu legacy hoặc quyền tài khoản từ signaling.
// Đồng thời phục vụ web client (pc/viewer) để PC và điện thoại mở bằng trình duyệt.
package main

import (
	"context"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/hmac"
	"crypto/rand"
	"crypto/sha1"
	"crypto/sha256"
	"crypto/subtle"
	"crypto/tls"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/base64"
	"encoding/hex"
	"encoding/json"
	"flag"
	"fmt"
	"log"
	"math/big"
	"net"
	"net/http"
	"os"
	"path/filepath"
	"regexp"
	"strings"
	"sync"
	"time"

	"github.com/coder/websocket"
)

type msg map[string]any

type peer struct {
	conn             *websocket.Conn
	out              chan []byte
	ip               string
	role             string // "host" | "viewer" | ""
	hostID           string // role=host
	accountID        string
	accountTokenHash [32]byte
	secureTransport  bool
	sessions         map[string]*session // role=host: các phiên đang mở
	session          *session            // role=viewer
}

func newHostID(hosts map[string]string) (string, error) {
	for attempt := 0; attempt < 20; attempt++ {
		value, err := rand.Int(rand.Reader, big.NewInt(900_000_000_000))
		if err != nil {
			return "", fmt.Errorf("generate Host ID: %w", err)
		}
		id := fmt.Sprintf("%d", value.Int64()+100_000_000_000)
		if !idPattern.MatchString(id) {
			return "", fmt.Errorf("generated invalid Host ID")
		}
		if _, exists := hosts[id]; !exists {
			return id, nil
		}
	}
	return "", fmt.Errorf("cannot allocate a unique Host ID")
}

func validHostKey(key string) bool {
	decoded, err := hex.DecodeString(key)
	return err == nil && len(decoded) == 32
}

func (h *hub) authorizeHost(key string) (string, string, error) {
	if id, found, err := h.registeredHostID(key); err != nil {
		return "", "registry-error", err
	} else if found {
		return id, "", nil
	}

	keyHashBytes := sha256.Sum256([]byte(key))
	keyHash := hex.EncodeToString(keyHashBytes[:])
	id, err := newHostID(h.hostKeys)
	if err != nil {
		return "", "registry-error", err
	}
	h.hostKeys[id] = keyHash
	var errSave error
	if h.db != nil {
		errSave = h.db.saveHostKey(id, keyHash)
	} else {
		errSave = saveHostRegistry(h.registryPath, h.hostKeys)
	}
	if errSave != nil {
		delete(h.hostKeys, id)
		return "", "registry-error", errSave
	}
	return id, "", nil
}

func (h *hub) registeredHostID(key string) (string, bool, error) {
	keyHashBytes := sha256.Sum256([]byte(key))
	for id, registeredHash := range h.hostKeys {
		registeredHashBytes, err := hex.DecodeString(registeredHash)
		if err != nil {
			return "", false, fmt.Errorf("invalid stored key hash for ID %s", id)
		}
		if subtle.ConstantTimeCompare(keyHashBytes[:], registeredHashBytes) != 1 {
			continue
		}
		return id, true, nil
	}
	return "", false, nil
}

type session struct {
	id         string
	host       *peer
	viewer     *peer
	accepted   bool
	iceServers []msg
}

type hub struct {
	mu                   sync.Mutex
	hosts                map[string]*peer
	sessions             map[string]*session
	accountSessions      map[[32]byte]accountSession
	pairCodes            map[string]accountPairCode
	attempts             map[string][]time.Time
	registrationAttempts map[string][]time.Time
	accountAttempts      map[string][]time.Time
	hostKeys             map[string]string
	accounts             accountStore
	db                   *sqliteStore
	registryPath         string
	accountStorePath     string
	lastAttemptCleanup   time.Time
	turnURL              string
	turnSecret           string
	trustedProxies       []*net.IPNet
	ice                  []msg
}

var idPattern = regexp.MustCompile(`^[0-9]{6,12}$`)

const (
	maxAttemptsPerMinute          = 10
	maxHostRegistrationsPerMinute = 30
	maxAccountActionsPerMinute    = 60
	writeTimeout                  = 10 * time.Second
	pingInterval                  = 20 * time.Second
	turnCredentialTTL             = 24 * time.Hour
)

type hostRegistry struct {
	Hosts map[string]string `json:"hosts"`
}

func loadHostRegistry(path string) (map[string]string, error) {
	data, err := os.ReadFile(path)
	if os.IsNotExist(err) {
		return map[string]string{}, nil
	}
	if err != nil {
		return nil, fmt.Errorf("read Host registry: %w", err)
	}

	var registry hostRegistry
	if err := json.Unmarshal(data, &registry); err != nil {
		return nil, fmt.Errorf("parse Host registry: %w", err)
	}
	if registry.Hosts == nil {
		registry.Hosts = map[string]string{}
	}
	seenKeys := map[string]bool{}
	for id, hash := range registry.Hosts {
		decoded, err := hex.DecodeString(hash)
		if !idPattern.MatchString(id) || err != nil || len(decoded) != sha256.Size {
			return nil, fmt.Errorf("invalid Host registry entry for ID %q", id)
		}
		if seenKeys[hash] {
			return nil, fmt.Errorf("duplicate Host key in registry for ID %q", id)
		}
		seenKeys[hash] = true
	}
	return registry.Hosts, nil
}

func saveHostRegistry(path string, hosts map[string]string) error {
	data, err := json.MarshalIndent(hostRegistry{Hosts: hosts}, "", "  ")
	if err != nil {
		return fmt.Errorf("encode Host registry: %w", err)
	}
	if err := os.MkdirAll(filepath.Dir(path), 0700); err != nil {
		return fmt.Errorf("create Host registry directory: %w", err)
	}
	tempPath := path + ".tmp-" + randomHex(8)
	if err := os.WriteFile(tempPath, data, 0600); err != nil {
		return fmt.Errorf("write temporary Host registry: %w", err)
	}
	if err := os.Rename(tempPath, path); err != nil {
		_ = os.Remove(tempPath)
		return fmt.Errorf("replace Host registry: %w", err)
	}
	return nil
}

func main() {
	addr := flag.String("addr", ":8080", "địa chỉ lắng nghe")
	webDir := flag.String("web", "../../pc/viewer", "thư mục web client (rỗng = không phục vụ)")
	registryPath := flag.String("host-registry", "data/hosts.json", "file lưu ID và hash khóa riêng của Host")
	accountStorePath := flag.String("account-store", "data/accounts.json", "file lưu tài khoản người dùng")
	dbPath := flag.String("db", "", "file SQLite lưu tài khoản, thiết bị và phiên (mặc định remotedesk.db cùng thư mục account-store)")
	stun := flag.String("stun", "stun:stun.l.google.com:19302", "danh sách STUN, cách nhau bởi dấu phẩy")
	turnURL := flag.String("turn", "", "TURN URL (ví dụ turn:turn.example.com:3478?transport=udp)")
	turnUser := flag.String("turn-user", "", "TURN username")
	turnPass := flag.String("turn-pass", "", "TURN password")
	turnRESTSecret := os.Getenv("REMOTEDESK_TURN_SECRET")
	trustedProxyCIDRs := flag.String("trusted-proxy", "", "CIDR các reverse proxy tin cậy, phân tách bằng dấu phẩy")
	useTLS := flag.Bool("tls", false, "bật HTTPS/WSS với chứng chỉ tự ký (cần cho Keyboard Lock/fullscreen trên trình duyệt qua LAN)")
	certFile := flag.String("cert", "", "file chứng chỉ TLS (thay cho chứng chỉ tự ký)")
	keyFile := flag.String("key", "", "file khóa TLS")
	flag.Parse()

	resolvedDBPath := *dbPath
	if resolvedDBPath == "" {
		resolvedDBPath = filepath.Join(filepath.Dir(*accountStorePath), "remotedesk.db")
	}
	dbStore, dbErr := openSQLiteStore(resolvedDBPath, *registryPath, *accountStorePath)
	if dbErr != nil {
		log.Fatal(dbErr)
	}
	defer dbStore.Close()
	hostKeys, accounts, accountSessions, loadErr := dbStore.loadAll()
	if loadErr != nil {
		log.Fatal(loadErr)
	}
	if *turnURL == "" && (turnRESTSecret != "" || *turnUser != "" || *turnPass != "") {
		log.Fatal("cần cấu hình -turn khi bật xác thực TURN")
	}
	if turnRESTSecret != "" && len(turnRESTSecret) < 32 {
		log.Fatal("REMOTEDESK_TURN_SECRET phải có ít nhất 32 ký tự ngẫu nhiên")
	}
	if turnRESTSecret != "" && (*turnUser != "" || *turnPass != "") {
		log.Fatal("không dùng đồng thời TURN REST secret và -turn-user/-turn-pass")
	}
	if (*turnUser == "") != (*turnPass == "") {
		log.Fatal("cần cấu hình đồng thời -turn-user và -turn-pass")
	}
	trustedProxies, proxyErr := parseTrustedProxies(*trustedProxyCIDRs)
	if proxyErr != nil {
		log.Fatal(proxyErr)
	}

	h := &hub{
		hosts:                map[string]*peer{},
		sessions:             map[string]*session{},
		accountSessions:      accountSessions,
		pairCodes:            map[string]accountPairCode{},
		attempts:             map[string][]time.Time{},
		registrationAttempts: map[string][]time.Time{},
		accountAttempts:      map[string][]time.Time{},
		hostKeys:             hostKeys,
		accounts:             accounts,
		db:                   dbStore,
		registryPath:         *registryPath,
		accountStorePath:     *accountStorePath,
		turnURL:              *turnURL,
		turnSecret:           turnRESTSecret,
		trustedProxies:       trustedProxies,
	}
	for _, s := range strings.Split(*stun, ",") {
		if s = strings.TrimSpace(s); s != "" {
			h.ice = append(h.ice, msg{"urls": s})
		}
	}
	if *turnURL != "" && turnRESTSecret == "" {
		h.ice = append(h.ice, msg{"urls": *turnURL, "username": *turnUser, "credential": *turnPass})
	}

	mux := http.NewServeMux()
	mux.HandleFunc("/ws", h.serveWS)
	mux.HandleFunc("/api/auth/", h.handleAuthAPI)
	mux.HandleFunc("/api/devices", h.handleAuthAPI)
	mux.HandleFunc("/api/devices/", h.handleAuthAPI)
	mux.HandleFunc("/healthz", func(w http.ResponseWriter, _ *http.Request) { w.Write([]byte("ok")) })
	if *webDir != "" {
		abs, _ := filepath.Abs(*webDir)
		if st, err := os.Stat(abs); err == nil && st.IsDir() {
			fs := http.FileServer(http.Dir(abs))
			mux.Handle("/", http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
				w.Header().Set("Cache-Control", "no-cache")
				fs.ServeHTTP(w, r)
			}))
			log.Printf("web client: %s", abs)
		} else {
			log.Printf("cảnh báo: không tìm thấy thư mục web %s", abs)
		}
	}

	srv := &http.Server{Addr: *addr, Handler: mux, ReadHeaderTimeout: 10 * time.Second}
	scheme := "http"
	if *useTLS || *certFile != "" {
		scheme = "https"
		if *certFile == "" {
			cert, err := selfSignedCert()
			if err != nil {
				log.Fatalf("tạo chứng chỉ tự ký: %v", err)
			}
			srv.TLSConfig = &tls.Config{Certificates: []tls.Certificate{cert}}
		}
	}

	_, port, _ := net.SplitHostPort(*addr)
	for _, ip := range localIPs() {
		log.Printf("mở trên PC/điện thoại: %s://%s:%s", scheme, ip, port)
	}

	var err error
	if scheme == "https" {
		err = srv.ListenAndServeTLS(*certFile, *keyFile)
	} else {
		err = srv.ListenAndServe()
	}
	log.Fatal(err)
}

func (h *hub) serveWS(w http.ResponseWriter, r *http.Request) {
	c, err := websocket.Accept(w, r, &websocket.AcceptOptions{})
	if err != nil {
		return
	}
	c.SetReadLimit(1 << 20)
	p := &peer{
		conn:            c,
		out:             make(chan []byte, 256),
		ip:              clientIP(r, h.trustedProxies),
		secureTransport: h.isSecureRequest(r),
		sessions:        map[string]*session{},
	}

	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	go p.writeLoop(ctx)
	defer h.drop(p)

	for {
		_, data, err := c.Read(ctx)
		if err != nil {
			return
		}
		var m msg
		if json.Unmarshal(data, &m) != nil {
			continue
		}
		h.handle(p, m)
	}
}

func (p *peer) writeLoop(ctx context.Context) {
	ticker := time.NewTicker(pingInterval)
	defer ticker.Stop()
	for {
		select {
		case b := <-p.out:
			wctx, cancel := context.WithTimeout(ctx, writeTimeout)
			err := p.conn.Write(wctx, websocket.MessageText, b)
			cancel()
			if err != nil {
				p.conn.Close(websocket.StatusGoingAway, "write failed")
				return
			}
		case <-ticker.C:
			pctx, cancel := context.WithTimeout(ctx, writeTimeout)
			err := p.conn.Ping(pctx)
			cancel()
			if err != nil {
				p.conn.Close(websocket.StatusGoingAway, "ping failed")
				return
			}
		case <-ctx.Done():
			return
		}
	}
}

func send(p *peer, m msg) {
	if p == nil {
		return
	}
	b, _ := json.Marshal(m)
	select {
	case p.out <- b:
	default:
		log.Printf("hàng đợi gửi đầy, bỏ message tới %s", p.ip)
	}
}

func str(v any) string {
	s, _ := v.(string)
	return s
}

func (h *hub) handle(p *peer, m msg) {
	h.mu.Lock()
	defer h.mu.Unlock()

	switch str(m["type"]) {
	case "authenticate":
		if p.role != "" || p.accountID != "" {
			send(p, msg{"type": "auth-error", "reason": "bad-request"})
			return
		}
		if !p.secureTransport {
			p.role = "rejected"
			send(p, msg{"type": "auth-error", "reason": "https-required"})
			return
		}
		tokenHash, validToken := accountTokenHashString(str(m["token"]))
		account, ok := h.accountSessionForHashLocked(tokenHash)
		if !validToken || !ok {
			p.role = "rejected"
			send(p, msg{"type": "auth-error", "reason": "unauthorized"})
			return
		}
		p.accountID = account.AccountID
		p.accountTokenHash = tokenHash
		send(p, msg{"type": "authenticated", "email": account.Email})

	case "register":
		if p.role != "" || p.accountID != "" {
			send(p, msg{"type": "error", "reason": "bad-register"})
			return
		}
		if !h.allowHostRegistration(p.ip) {
			p.role = "rejected"
			send(p, msg{"type": "error", "reason": "rate-limited"})
			return
		}
		key := str(m["key"])
		if !validHostKey(key) {
			p.role = "rejected"
			send(p, msg{"type": "error", "reason": "unauthorized-host"})
			return
		}
		deviceName := sanitizeDeviceName(str(m["name"]))
		pairCode := str(m["pairCode"])
		claimEmail := str(m["accountEmail"])
		claimPassword := str(m["accountPassword"])
		var claimAccountID string
		var pairing accountPairCode
		if claimEmail != "" || claimPassword != "" {
			if !p.secureTransport {
				p.role = "rejected"
				send(p, msg{"type": "error", "reason": "pair-code-https-required"})
				return
			}
			email, validEmail := normalizeAccountEmail(claimEmail)
			rec, found := h.accounts.Accounts[email]
			hash := rec.PasswordHash
			if !validEmail || !found {
				hash = dummyAccountPasswordHash
			}
			if !verifyAccountPassword(hash, claimPassword) || !validEmail || !found {
				p.role = "rejected"
				send(p, msg{"type": "error", "reason": "account-invalid-credentials"})
				return
			}
			claimAccountID = rec.ID
		} else if pairCode != "" {
			if !p.secureTransport {
				p.role = "rejected"
				send(p, msg{"type": "error", "reason": "pair-code-https-required"})
				return
			}
			var ok bool
			pairing, ok = h.pairCodes[pairCode]
			if !ok || time.Now().After(pairing.ExpiresAt) {
				delete(h.pairCodes, pairCode)
				id, registered, err := h.registeredHostID(key)
				if err != nil {
					p.role = "rejected"
					log.Printf("cannot validate Host identity: %v", err)
					send(p, msg{"type": "error", "reason": "registry-error"})
					return
				}
				if !registered {
					p.role = "rejected"
					send(p, msg{"type": "error", "reason": "pair-code-invalid"})
					return
				}
				if _, alreadyPaired := h.accounts.Devices[id]; !alreadyPaired {
					p.role = "rejected"
					send(p, msg{"type": "error", "reason": "pair-code-invalid"})
					return
				}
				pairCode = ""
			} else {
				claimAccountID = pairing.AccountID
			}
		}
		id, reason, err := h.authorizeHost(key)
		if err != nil {
			p.role = "rejected"
			if reason == "registry-error" {
				log.Printf("cannot persist Host registration: %v", err)
			}
			send(p, msg{"type": "error", "reason": reason})
			return
		}
		if old, ok := h.hosts[id]; ok && old != p {
			send(p, msg{"type": "error", "reason": "id-in-use"})
			return
		}
		if claimAccountID != "" {
			if device, alreadyPaired := h.accounts.Devices[id]; alreadyPaired {
				if device.OwnerID != claimAccountID {
					p.role = "rejected"
					send(p, msg{"type": "error", "reason": "already-paired"})
					return
				}
				if (device.Name == "" || device.Name == id) && deviceName != "" {
					device.Name = deviceName
					h.accounts.Devices[id] = device
					_ = h.persistDeviceRenameLocked(device)
				}
			} else {
				nameToSave := deviceName
				if nameToSave == "" {
					nameToSave = id
				}
				device := accountDevice{ID: id, OwnerID: claimAccountID, Name: nameToSave, PairedAt: time.Now().UTC()}
				h.accounts.Devices[id] = device
				if err := h.persistDeviceUpsertLocked(device); err != nil {
					delete(h.accounts.Devices, id)
					p.role = "rejected"
					log.Printf("cannot persist Host pairing: %v", err)
					send(p, msg{"type": "error", "reason": "registry-error"})
					return
				}
			}
			if pairCode != "" {
				delete(h.pairCodes, pairCode)
			}
		} else if device, alreadyPaired := h.accounts.Devices[id]; alreadyPaired {
			if (device.Name == "" || device.Name == id) && deviceName != "" {
				device.Name = deviceName
				h.accounts.Devices[id] = device
				_ = h.persistDeviceRenameLocked(device)
			}
		}
		p.role, p.hostID = "host", id
		h.hosts[id] = p
		log.Printf("host %s online (%s)", id, p.ip)
		_, accountPaired := h.accounts.Devices[id]
		send(p, msg{"type": "registered", "id": id, "accountPaired": accountPaired, "iceServers": h.ice})

	case "connect":
		if p.role != "" {
			send(p, msg{"type": "rejected", "reason": "bad-request"})
			return
		}
		if p.accountID != "" {
			account, ok := h.accountSessionForHashLocked(p.accountTokenHash)
			if !ok || account.AccountID != p.accountID {
				send(p, msg{"type": "rejected", "reason": "unauthorized"})
				return
			}
			if !h.allowAccountAction(p.accountID) {
				send(p, msg{"type": "rejected", "reason": "rate-limited"})
				return
			}
		} else if !h.allow(p.ip) {
			send(p, msg{"type": "rejected", "reason": "rate-limited"})
			return
		}
		host := h.hosts[str(m["id"])]
		if host == nil {
			send(p, msg{"type": "rejected", "reason": "offline"})
			return
		}
		_, paired := h.accounts.Devices[str(m["id"])]
		accountAuthorized := false
		if paired {
			device := h.accounts.Devices[str(m["id"])]
			if p.accountID == "" || p.accountID != device.OwnerID {
				send(p, msg{"type": "rejected", "reason": "unauthorized"})
				return
			}
			accountAuthorized = true
			// Người dùng vào lại ngay sau khi thoát: kết thúc phiên cũ của chính tài khoản này
			// (có thể còn sót do tin "bye" chưa tới) thay vì báo Host bận.
			for _, old := range host.sessions {
				if old.viewer != nil && old.viewer != p && old.viewer.accountID == p.accountID {
					h.endSession(old, true, true)
				}
			}
		} else if p.accountID != "" {
			send(p, msg{"type": "rejected", "reason": "not-paired"})
			return
		} else if str(m["password"]) == "" {
			send(p, msg{"type": "rejected", "reason": "unauthorized"})
			return
		}
		s := &session{id: "s_" + randomHex(8), host: host, viewer: p, iceServers: h.iceServersForSession()}
		h.sessions[s.id] = s
		host.sessions[s.id] = s
		p.role, p.session = "viewer", s
		send(host, msg{
			"type":              "connect",
			"session":           s.id,
			"password":          str(m["password"]),
			"accountAuthorized": accountAuthorized,
			"ip":                p.ip,
			"iceServers":        s.iceServers,
		})

	case "accept":
		if s := h.hostSession(p, m); s != nil {
			s.accepted = true
			log.Printf("phiên %s: %s -> host %s", s.id, s.viewer.ip, p.hostID)
			send(s.viewer, msg{"type": "accepted", "iceServers": s.iceServers})
		}

	case "reject":
		if s := h.hostSession(p, m); s != nil {
			send(s.viewer, msg{"type": "rejected", "reason": str(m["reason"])})
			h.endSession(s, false, false)
		}

	case "signal":
		if p.role == "host" {
			if s := h.hostSession(p, m); s != nil && s.accepted {
				send(s.viewer, msg{"type": "signal", "data": m["data"]})
			}
		} else if p.role == "viewer" && p.session != nil && p.session.accepted {
			send(p.session.host, msg{"type": "signal", "session": p.session.id, "data": m["data"]})
		}

	case "bye":
		if p.role == "host" {
			if s := h.hostSession(p, m); s != nil {
				h.endSession(s, false, true)
			}
		} else if p.role == "viewer" && p.session != nil {
			h.endSession(p.session, true, false)
		}
	}
}

func (h *hub) hostSession(p *peer, m msg) *session {
	if p.role != "host" {
		return nil
	}
	s := h.sessions[str(m["session"])]
	if s == nil || s.host != p {
		return nil
	}
	return s
}

func (h *hub) iceServersForSession() []msg {
	servers := append([]msg(nil), h.ice...)
	if h.turnURL == "" || h.turnSecret == "" {
		return servers
	}
	username, credential := turnRESTCredential(h.turnSecret, time.Now().Add(turnCredentialTTL), "remotedesk")
	return append(servers, msg{"urls": h.turnURL, "username": username, "credential": credential})
}

// coturn REST credentials encode expiry in the username and an HMAC-SHA1 password.
func turnRESTCredential(secret string, expiresAt time.Time, user string) (string, string) {
	username := fmt.Sprintf("%d:%s", expiresAt.Unix(), user)
	mac := hmac.New(sha1.New, []byte(secret))
	_, _ = mac.Write([]byte(username))
	return username, base64.StdEncoding.EncodeToString(mac.Sum(nil))
}

// endSession xóa phiên và báo cho các bên còn lại.
func (h *hub) endSession(s *session, notifyHost, notifyViewer bool) {
	delete(h.sessions, s.id)
	delete(s.host.sessions, s.id)
	if s.viewer.session == s {
		s.viewer.session = nil
	}
	if notifyHost {
		send(s.host, msg{"type": "peer-left", "session": s.id})
	}
	if notifyViewer {
		send(s.viewer, msg{"type": "peer-left"})
	}
}

func (h *hub) drop(p *peer) {
	h.mu.Lock()
	defer h.mu.Unlock()
	switch p.role {
	case "host":
		if h.hosts[p.hostID] == p {
			delete(h.hosts, p.hostID)
			log.Printf("host %s offline", p.hostID)
		}
		for _, s := range p.sessions {
			h.endSession(s, false, true)
		}
	case "viewer":
		if p.session != nil {
			h.endSession(p.session, true, false)
		}
	}
}

// allow giới hạn số lần xin kết nối mỗi IP để chống dò mật khẩu.
func (h *hub) allow(ip string) bool {
	now := time.Now()
	h.pruneAttempts(now)
	return allowAttempt(h.attempts, ip, now, maxAttemptsPerMinute)
}

// allowAccountAction giới hạn thao tác của người dùng đã đăng nhập theo tài khoản (không dùng chung
// bộ đếm theo IP vốn để chống dò mật khẩu, tránh tự chặn khi dùng bình thường).
func (h *hub) allowAccountAction(accountID string) bool {
	now := time.Now()
	if h.accountAttempts == nil {
		h.accountAttempts = map[string][]time.Time{}
	}
	return allowAttempt(h.accountAttempts, accountID, now, maxAccountActionsPerMinute)
}

func (h *hub) allowHostRegistration(ip string) bool {
	now := time.Now()
	h.pruneAttempts(now)
	return allowAttempt(h.registrationAttempts, ip, now, maxHostRegistrationsPerMinute)
}

func (h *hub) pruneAttempts(now time.Time) {
	if now.Sub(h.lastAttemptCleanup) >= time.Minute {
		for _, attempts := range []map[string][]time.Time{h.attempts, h.registrationAttempts} {
			for key, timestamps := range attempts {
				kept := timestamps[:0]
				for _, t := range timestamps {
					if now.Sub(t) < time.Minute {
						kept = append(kept, t)
					}
				}
				if len(kept) == 0 {
					delete(attempts, key)
				} else {
					attempts[key] = kept
				}
			}
		}
		h.lastAttemptCleanup = now
	}
}

func allowAttempt(attempts map[string][]time.Time, ip string, now time.Time, limit int) bool {
	list := attempts[ip][:0]
	for _, t := range attempts[ip] {
		if now.Sub(t) < time.Minute {
			list = append(list, t)
		}
	}
	if len(list) >= limit {
		attempts[ip] = list
		return false
	}
	attempts[ip] = append(list, now)
	return true
}

func parseTrustedProxies(value string) ([]*net.IPNet, error) {
	var proxies []*net.IPNet
	for _, entry := range strings.Split(value, ",") {
		entry = strings.TrimSpace(entry)
		if entry == "" {
			continue
		}
		_, network, err := net.ParseCIDR(entry)
		if err != nil {
			return nil, fmt.Errorf("CIDR trusted proxy không hợp lệ %q: %w", entry, err)
		}
		proxies = append(proxies, network)
	}
	return proxies, nil
}

func clientIP(r *http.Request, trustedProxies []*net.IPNet) string {
	host, _, err := net.SplitHostPort(r.RemoteAddr)
	if err != nil {
		host = r.RemoteAddr
	}
	remoteIP := net.ParseIP(host)
	if remoteIP == nil {
		return host
	}
	for _, proxy := range trustedProxies {
		if !proxy.Contains(remoteIP) {
			continue
		}
		forwarded := strings.Split(r.Header.Get("X-Forwarded-For"), ",")
		if candidate := net.ParseIP(strings.TrimSpace(forwarded[len(forwarded)-1])); candidate != nil {
			return candidate.String()
		}
		break
	}
	return remoteIP.String()
}

func randomHex(n int) string {
	b := make([]byte, n)
	rand.Read(b)
	return hex.EncodeToString(b)
}

func localIPs() []string {
	var ips []string
	ifaces, _ := net.Interfaces()
	for _, iface := range ifaces {
		if iface.Flags&net.FlagUp == 0 || iface.Flags&net.FlagLoopback != 0 {
			continue
		}
		addrs, _ := iface.Addrs()
		for _, a := range addrs {
			if ipnet, ok := a.(*net.IPNet); ok && ipnet.IP.To4() != nil {
				ips = append(ips, ipnet.IP.String())
			}
		}
	}
	return append(ips, "localhost")
}

func selfSignedCert() (tls.Certificate, error) {
	key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		return tls.Certificate{}, err
	}
	tmpl := &x509.Certificate{
		SerialNumber: big.NewInt(time.Now().UnixNano()),
		Subject:      pkix.Name{CommonName: "RemoteDesk dev"},
		NotBefore:    time.Now().Add(-time.Hour),
		NotAfter:     time.Now().AddDate(1, 0, 0),
		KeyUsage:     x509.KeyUsageDigitalSignature,
		ExtKeyUsage:  []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth},
		DNSNames:     []string{"localhost"},
	}
	for _, ip := range localIPs() {
		if parsed := net.ParseIP(ip); parsed != nil {
			tmpl.IPAddresses = append(tmpl.IPAddresses, parsed)
		}
	}
	der, err := x509.CreateCertificate(rand.Reader, tmpl, tmpl, &key.PublicKey, key)
	if err != nil {
		return tls.Certificate{}, err
	}
	return tls.Certificate{Certificate: [][]byte{der}, PrivateKey: key}, nil
}

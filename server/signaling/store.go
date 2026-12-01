package main

import (
	"database/sql"
	"encoding/hex"
	"fmt"
	"os"
	"path/filepath"
	"time"

	_ "modernc.org/sqlite"
)

type sqliteStore struct {
	db *sql.DB
}

func openSQLiteStore(dbPath, legacyHostsPath, legacyAccountsPath string) (*sqliteStore, error) {
	if err := os.MkdirAll(filepath.Dir(dbPath), 0700); err != nil {
		return nil, fmt.Errorf("create database directory: %w", err)
	}
	db, err := sql.Open("sqlite", dbPath)
	if err != nil {
		return nil, fmt.Errorf("open sqlite database: %w", err)
	}
	db.SetMaxOpenConns(1)

	if _, err := db.Exec(`
		PRAGMA journal_mode = WAL;
		PRAGMA busy_timeout = 5000;
		PRAGMA foreign_keys = ON;
		CREATE TABLE IF NOT EXISTS host_keys (
			id TEXT PRIMARY KEY,
			key_hash TEXT NOT NULL UNIQUE
		);
		CREATE TABLE IF NOT EXISTS accounts (
			id TEXT PRIMARY KEY,
			email TEXT NOT NULL UNIQUE,
			password_hash TEXT NOT NULL,
			created_at INTEGER NOT NULL
		);
		CREATE TABLE IF NOT EXISTS account_sessions (
			token_hash TEXT PRIMARY KEY,
			account_id TEXT NOT NULL,
			email TEXT NOT NULL,
			expires_at INTEGER NOT NULL,
			FOREIGN KEY(account_id) REFERENCES accounts(id) ON DELETE CASCADE
		);
		CREATE TABLE IF NOT EXISTS devices (
			id TEXT PRIMARY KEY,
			owner_id TEXT NOT NULL,
			name TEXT NOT NULL DEFAULT '',
			paired_at INTEGER NOT NULL,
			FOREIGN KEY(owner_id) REFERENCES accounts(id) ON DELETE CASCADE
		);
	`); err != nil {
		_ = db.Close()
		return nil, fmt.Errorf("initialize sqlite schema: %w", err)
	}

	s := &sqliteStore{db: db}
	if err := s.migrateLegacy(legacyHostsPath, legacyAccountsPath); err != nil {
		_ = db.Close()
		return nil, err
	}
	return s, nil
}

func (s *sqliteStore) Close() error {
	if s == nil || s.db == nil {
		return nil
	}
	return s.db.Close()
}

func (s *sqliteStore) migrateLegacy(hostsPath, accountsPath string) error {
	if hostsPath != "" {
		var count int
		if err := s.db.QueryRow(`SELECT COUNT(*) FROM host_keys`).Scan(&count); err == nil && count == 0 {
			hostKeys, err := loadHostRegistry(hostsPath)
			if err != nil {
				return err
			}
			for id, hash := range hostKeys {
				if _, err := s.db.Exec(`INSERT OR IGNORE INTO host_keys (id, key_hash) VALUES (?, ?)`, id, hash); err != nil {
					return fmt.Errorf("migrate host key %s: %w", id, err)
				}
			}
		}
	}
	if accountsPath != "" {
		var count int
		if err := s.db.QueryRow(`SELECT COUNT(*) FROM accounts`).Scan(&count); err == nil && count == 0 {
			store, err := loadAccountStore(accountsPath)
			if err != nil {
				return err
			}
			for _, acc := range store.Accounts {
				if _, err := s.db.Exec(
					`INSERT OR IGNORE INTO accounts (id, email, password_hash, created_at) VALUES (?, ?, ?, ?)`,
					acc.ID, acc.Email, acc.PasswordHash, acc.CreatedAt.UTC().Unix(),
				); err != nil {
					return fmt.Errorf("migrate account %s: %w", acc.Email, err)
				}
			}
			for _, dev := range store.Devices {
				name := dev.Name
				if name == "" {
					name = dev.ID
				}
				if _, err := s.db.Exec(
					`INSERT OR IGNORE INTO devices (id, owner_id, name, paired_at) VALUES (?, ?, ?, ?)`,
					dev.ID, dev.OwnerID, name, dev.PairedAt.UTC().Unix(),
				); err != nil {
					return fmt.Errorf("migrate device %s: %w", dev.ID, err)
				}
			}
		}
	}
	return nil
}

func (s *sqliteStore) loadAll() (map[string]string, accountStore, map[[32]byte]accountSession, error) {
	hostKeys := map[string]string{}
	rows, err := s.db.Query(`SELECT id, key_hash FROM host_keys`)
	if err != nil {
		return nil, accountStore{}, nil, fmt.Errorf("query host keys: %w", err)
	}
	for rows.Next() {
		var id, hash string
		if err := rows.Scan(&id, &hash); err != nil {
			rows.Close()
			return nil, accountStore{}, nil, err
		}
		hostKeys[id] = hash
	}
	rows.Close()

	store := newAccountStore()
	accRows, err := s.db.Query(`SELECT id, email, password_hash, created_at FROM accounts`)
	if err != nil {
		return nil, accountStore{}, nil, fmt.Errorf("query accounts: %w", err)
	}
	for accRows.Next() {
		var rec accountRecord
		var createdAt int64
		if err := accRows.Scan(&rec.ID, &rec.Email, &rec.PasswordHash, &createdAt); err != nil {
			accRows.Close()
			return nil, accountStore{}, nil, err
		}
		rec.CreatedAt = time.Unix(createdAt, 0).UTC()
		store.Accounts[rec.Email] = rec
	}
	accRows.Close()

	devRows, err := s.db.Query(`SELECT id, owner_id, name, paired_at FROM devices`)
	if err != nil {
		return nil, accountStore{}, nil, fmt.Errorf("query devices: %w", err)
	}
	for devRows.Next() {
		var dev accountDevice
		var pairedAt int64
		if err := devRows.Scan(&dev.ID, &dev.OwnerID, &dev.Name, &pairedAt); err != nil {
			devRows.Close()
			return nil, accountStore{}, nil, err
		}
		dev.PairedAt = time.Unix(pairedAt, 0).UTC()
		store.Devices[dev.ID] = dev
	}
	devRows.Close()

	sessions := map[[32]byte]accountSession{}
	nowUnix := time.Now().UTC().Unix()
	_, _ = s.db.Exec(`DELETE FROM account_sessions WHERE expires_at > 0 AND expires_at <= ?`, nowUnix)
	sessRows, err := s.db.Query(
		`SELECT token_hash, account_id, email, expires_at FROM account_sessions WHERE expires_at = 0 OR expires_at > ?`,
		nowUnix,
	)
	if err != nil {
		return nil, accountStore{}, nil, fmt.Errorf("query account sessions: %w", err)
	}
	for sessRows.Next() {
		var hashHex string
		var sess accountSession
		var expiresAt int64
		if err := sessRows.Scan(&hashHex, &sess.AccountID, &sess.Email, &expiresAt); err != nil {
			sessRows.Close()
			return nil, accountStore{}, nil, err
		}
		b, err := hex.DecodeString(hashHex)
		if err != nil || len(b) != 32 {
			continue
		}
		var hash [32]byte
		copy(hash[:], b)
		if expiresAt > 0 {
			sess.ExpiresAt = time.Unix(expiresAt, 0).UTC()
		}
		sessions[hash] = sess
	}
	sessRows.Close()

	return hostKeys, store, sessions, nil
}

func (s *sqliteStore) saveHostKey(id, keyHash string) error {
	_, err := s.db.Exec(`INSERT OR REPLACE INTO host_keys (id, key_hash) VALUES (?, ?)`, id, keyHash)
	return err
}

func (s *sqliteStore) insertAccount(rec accountRecord) error {
	_, err := s.db.Exec(
		`INSERT INTO accounts (id, email, password_hash, created_at) VALUES (?, ?, ?, ?)`,
		rec.ID, rec.Email, rec.PasswordHash, rec.CreatedAt.UTC().Unix(),
	)
	return err
}

func (s *sqliteStore) updateAccountPassword(accountID, passwordHash string) error {
	_, err := s.db.Exec(`UPDATE accounts SET password_hash = ? WHERE id = ?`, passwordHash, accountID)
	return err
}

func (s *sqliteStore) upsertDevice(dev accountDevice) error {
	_, err := s.db.Exec(
		`INSERT INTO devices (id, owner_id, name, paired_at) VALUES (?, ?, ?, ?)
		 ON CONFLICT(id) DO UPDATE SET owner_id = excluded.owner_id, name = excluded.name`,
		dev.ID, dev.OwnerID, dev.Name, dev.PairedAt.UTC().Unix(),
	)
	return err
}

func (s *sqliteStore) renameDevice(id, ownerID, name string) error {
	_, err := s.db.Exec(`UPDATE devices SET name = ? WHERE id = ? AND owner_id = ?`, name, id, ownerID)
	return err
}

func (s *sqliteStore) deleteDevice(id, ownerID string) error {
	_, err := s.db.Exec(`DELETE FROM devices WHERE id = ? AND owner_id = ?`, id, ownerID)
	return err
}

func (s *sqliteStore) saveSession(tokenHash [32]byte, sess accountSession) error {
	var expiresAt int64
	if !sess.ExpiresAt.IsZero() {
		expiresAt = sess.ExpiresAt.UTC().Unix()
	}
	_, err := s.db.Exec(
		`INSERT OR REPLACE INTO account_sessions (token_hash, account_id, email, expires_at) VALUES (?, ?, ?, ?)`,
		hex.EncodeToString(tokenHash[:]), sess.AccountID, sess.Email, expiresAt,
	)
	return err
}

func (s *sqliteStore) deleteSession(tokenHash [32]byte) error {
	_, err := s.db.Exec(`DELETE FROM account_sessions WHERE token_hash = ?`, hex.EncodeToString(tokenHash[:]))
	return err
}

func (s *sqliteStore) deleteOtherSessions(accountID string, keepHash [32]byte) error {
	_, err := s.db.Exec(
		`DELETE FROM account_sessions WHERE account_id = ? AND token_hash != ?`,
		accountID, hex.EncodeToString(keepHash[:]),
	)
	return err
}

package store

import (
	"database/sql"
	"encoding/json"
	"errors"
	"os"
	"path/filepath"
	"strings"
	"time"

	_ "modernc.org/sqlite"
)

var (
	ErrNotFound = errors.New("not found")
	ErrConflict = errors.New("conflict")
)

type User struct {
	ID           int64  `json:"id"`
	Username     string `json:"username"`
	PasswordHash string `json:"-"`
	Role         string `json:"role"` // "admin" | "user"
	Disabled     bool   `json:"disabled"`
	CreatedAt    int64  `json:"created_at"`
}

type InviteCode struct {
	Code      string `json:"code"`
	CreatedBy int64  `json:"created_by"`
	MaxUses   int    `json:"max_uses"`
	UsedCount int    `json:"used_count"`
	ExpiresAt int64  `json:"expires_at"`
	CreatedAt int64  `json:"created_at"`
}

type Device struct {
	DeviceID          string          `json:"device_id"`
	OwnerUserID       int64           `json:"owner_user_id"`
	PubKeyEd25519     string          `json:"pubkey_ed25519"`
	MachineID         string          `json:"machine_id"`
	Alias             string          `json:"alias"`
	GroupName         string          `json:"group_name"`
	IsFavorite        bool            `json:"is_favorite"`
	OSType            string          `json:"os_type"`
	OSVersion         string          `json:"os_version"`
	GPUName           string          `json:"gpu_name"`
	Monitors          json.RawMessage `json:"monitors"`
	LANIPs            json.RawMessage `json:"lan_ips"`
	MACAddrs          json.RawMessage `json:"mac_addrs"`
	QuickApps         json.RawMessage `json:"quick_apps"`
	ThumbnailPath     string          `json:"thumbnail_url"`
	AppVersion        string          `json:"app_version"`
	EncryptedPassword string          `json:"encrypted_password,omitempty"`
	Online            bool            `json:"online"`
	LastSeenAt        int64           `json:"last_seen_at"`
	CreatedAt         int64           `json:"created_at"`
}

type PairAssistCode struct {
	Code              string `json:"code"`
	Kind              string `json:"kind"` // "bind" | "assist"
	CreatorUserID     int64  `json:"creator_user_id"`
	TargetDeviceID    string `json:"target_device_id"`
	PermissionsMask   uint32 `json:"permissions_mask"`
	EphemeralPassword string `json:"ephemeral_password,omitempty"`
	ExpiresAt         int64  `json:"expires_at"`
	UsedAt            int64  `json:"used_at"`
	CreatedAt         int64  `json:"created_at"`
}

type SessionLog struct {
	ID                 int64  `json:"id"`
	ControllerDeviceID string `json:"controller_device_id"`
	TargetDeviceID     string `json:"target_device_id"`
	Mode               string `json:"mode"`
	Transport          string `json:"transport"`
	StartedAt          int64  `json:"started_at"`
	EndedAt            int64  `json:"ended_at"`
}

type Store struct {
	db *sql.DB
}

func Open(dbPath string) (*Store, error) {
	if err := os.MkdirAll(filepath.Dir(dbPath), 0o755); err != nil {
		return nil, err
	}
	dsn := dbPath + "?_pragma=journal_mode(WAL)&_pragma=busy_timeout(5000)&_pragma=foreign_keys(ON)&_pragma=synchronous(NORMAL)"
	db, err := sql.Open("sqlite", dsn)
	if err != nil {
		return nil, err
	}
	db.SetMaxOpenConns(1)
	db.SetMaxIdleConns(1)
	s := &Store{db: db}
	if err := s.migrate(); err != nil {
		_ = db.Close()
		return nil, err
	}
	return s, nil
}

func (s *Store) Close() error {
	return s.db.Close()
}

func (s *Store) migrate() error {
	const schema = `
CREATE TABLE IF NOT EXISTS settings (
	key TEXT PRIMARY KEY,
	value TEXT NOT NULL,
	updated_at INTEGER NOT NULL
);

CREATE TABLE IF NOT EXISTS users (
	id INTEGER PRIMARY KEY AUTOINCREMENT,
	username TEXT NOT NULL UNIQUE COLLATE NOCASE,
	password_hash TEXT NOT NULL,
	role TEXT NOT NULL DEFAULT 'user',
	disabled INTEGER NOT NULL DEFAULT 0,
	created_at INTEGER NOT NULL
);

CREATE TABLE IF NOT EXISTS refresh_tokens (
	token_hash TEXT PRIMARY KEY,
	user_id INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
	expires_at INTEGER NOT NULL,
	created_at INTEGER NOT NULL
);

CREATE TABLE IF NOT EXISTS invite_codes (
	code TEXT PRIMARY KEY,
	created_by INTEGER NOT NULL DEFAULT 0,
	max_uses INTEGER NOT NULL DEFAULT 1,
	used_count INTEGER NOT NULL DEFAULT 0,
	expires_at INTEGER NOT NULL,
	created_at INTEGER NOT NULL
);

CREATE TABLE IF NOT EXISTS devices (
	device_id TEXT PRIMARY KEY,
	owner_user_id INTEGER NOT NULL DEFAULT 0,
	pubkey_ed25519 TEXT NOT NULL,
	machine_id TEXT NOT NULL DEFAULT '',
	alias TEXT NOT NULL DEFAULT '',
	group_name TEXT NOT NULL DEFAULT '默认分组',
	is_favorite INTEGER NOT NULL DEFAULT 0,
	os_type TEXT NOT NULL DEFAULT '',
	os_version TEXT NOT NULL DEFAULT '',
	gpu_name TEXT NOT NULL DEFAULT '',
	monitors_json TEXT NOT NULL DEFAULT '[]',
	lan_ips_json TEXT NOT NULL DEFAULT '[]',
	mac_addrs_json TEXT NOT NULL DEFAULT '[]',
	quick_apps_json TEXT NOT NULL DEFAULT '[]',
	thumbnail_path TEXT NOT NULL DEFAULT '',
	app_version TEXT NOT NULL DEFAULT '',
	encrypted_password TEXT NOT NULL DEFAULT '',
	last_seen_at INTEGER NOT NULL DEFAULT 0,
	created_at INTEGER NOT NULL
);
CREATE INDEX IF NOT EXISTS idx_devices_owner ON devices(owner_user_id);

CREATE TABLE IF NOT EXISTS pair_assist_codes (
	code TEXT PRIMARY KEY,
	kind TEXT NOT NULL,
	creator_user_id INTEGER NOT NULL DEFAULT 0,
	target_device_id TEXT NOT NULL DEFAULT '',
	permissions_mask INTEGER NOT NULL DEFAULT 255,
	ephemeral_password TEXT NOT NULL DEFAULT '',
	expires_at INTEGER NOT NULL,
	used_at INTEGER NOT NULL DEFAULT 0,
	created_at INTEGER NOT NULL
);

CREATE TABLE IF NOT EXISTS session_logs (
	id INTEGER PRIMARY KEY AUTOINCREMENT,
	controller_device_id TEXT NOT NULL,
	target_device_id TEXT NOT NULL,
	mode TEXT NOT NULL DEFAULT 'desktop',
	transport TEXT NOT NULL DEFAULT 'unknown',
	started_at INTEGER NOT NULL,
	ended_at INTEGER NOT NULL DEFAULT 0
);
CREATE INDEX IF NOT EXISTS idx_session_logs_started ON session_logs(started_at DESC);

CREATE TABLE IF NOT EXISTS excluded_devices (
	owner_user_id INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
	device_key TEXT NOT NULL,
	excluded_at INTEGER NOT NULL,
	PRIMARY KEY (owner_user_id, device_key)
);
`
	_, err := s.db.Exec(schema)
	if err != nil {
		return err
	}
	// Idempotent migrations for pre-existing databases.
	_, _ = s.db.Exec(`ALTER TABLE devices ADD COLUMN encrypted_password TEXT NOT NULL DEFAULT ''`)
	_, _ = s.db.Exec(`ALTER TABLE pair_assist_codes ADD COLUMN ephemeral_password TEXT NOT NULL DEFAULT ''`)
	_, _ = s.db.Exec(`ALTER TABLE devices ADD COLUMN machine_id TEXT NOT NULL DEFAULT ''`)
	_, _ = s.db.Exec(`CREATE INDEX IF NOT EXISTS idx_devices_owner_machine ON devices(owner_user_id, machine_id)`)
	return nil
}

// --- Settings ---

func (s *Store) GetSetting(key string) (string, bool, error) {
	var val string
	err := s.db.QueryRow(`SELECT value FROM settings WHERE key = ?`, key).Scan(&val)
	if errors.Is(err, sql.ErrNoRows) {
		return "", false, nil
	}
	if err != nil {
		return "", false, err
	}
	return val, true, nil
}

func (s *Store) SetSetting(key, val string) error {
	_, err := s.db.Exec(
		`INSERT INTO settings(key, value, updated_at) VALUES(?, ?, ?)
		 ON CONFLICT(key) DO UPDATE SET value = excluded.value, updated_at = excluded.updated_at`,
		key, val, time.Now().Unix(),
	)
	return err
}

// --- Users ---

func (s *Store) CreateUser(username, passwordHash, role string) (*User, error) {
	now := time.Now().Unix()
	res, err := s.db.Exec(
		`INSERT INTO users(username, password_hash, role, disabled, created_at) VALUES(?, ?, ?, 0, ?)`,
		username, passwordHash, role, now,
	)
	if err != nil {
		return nil, ErrConflict
	}
	id, _ := res.LastInsertId()
	return &User{ID: id, Username: username, PasswordHash: passwordHash, Role: role, CreatedAt: now}, nil
}

func (s *Store) GetUserByUsername(username string) (*User, error) {
	var u User
	var dis int
	err := s.db.QueryRow(
		`SELECT id, username, password_hash, role, disabled, created_at FROM users WHERE username = ?`,
		username,
	).Scan(&u.ID, &u.Username, &u.PasswordHash, &u.Role, &dis, &u.CreatedAt)
	if errors.Is(err, sql.ErrNoRows) {
		return nil, ErrNotFound
	}
	if err != nil {
		return nil, err
	}
	u.Disabled = dis != 0
	return &u, nil
}

func (s *Store) GetUserByID(id int64) (*User, error) {
	var u User
	var dis int
	err := s.db.QueryRow(
		`SELECT id, username, password_hash, role, disabled, created_at FROM users WHERE id = ?`,
		id,
	).Scan(&u.ID, &u.Username, &u.PasswordHash, &u.Role, &dis, &u.CreatedAt)
	if errors.Is(err, sql.ErrNoRows) {
		return nil, ErrNotFound
	}
	if err != nil {
		return nil, err
	}
	u.Disabled = dis != 0
	return &u, nil
}

func (s *Store) ListUsers() ([]User, error) {
	rows, err := s.db.Query(`SELECT id, username, role, disabled, created_at FROM users ORDER BY id ASC`)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var out []User
	for rows.Next() {
		var u User
		var dis int
		if err := rows.Scan(&u.ID, &u.Username, &u.Role, &dis, &u.CreatedAt); err != nil {
			return nil, err
		}
		u.Disabled = dis != 0
		out = append(out, u)
	}
	return out, nil
}

func (s *Store) SetUserDisabled(id int64, disabled bool) error {
	v := 0
	if disabled {
		v = 1
	}
	_, err := s.db.Exec(`UPDATE users SET disabled = ? WHERE id = ?`, v, id)
	return err
}

func (s *Store) CountUsers() (int, error) {
	var n int
	err := s.db.QueryRow(`SELECT COUNT(*) FROM users`).Scan(&n)
	return n, err
}

// --- Refresh tokens ---

func (s *Store) SaveRefreshToken(tokenHash string, userID, expiresAt int64) error {
	_, err := s.db.Exec(
		`INSERT INTO refresh_tokens(token_hash, user_id, expires_at, created_at) VALUES(?, ?, ?, ?)`,
		tokenHash, userID, expiresAt, time.Now().Unix(),
	)
	return err
}

func (s *Store) ConsumeRefreshToken(tokenHash string) (int64, error) {
	now := time.Now().Unix()
	var userID int64
	err := s.db.QueryRow(
		`DELETE FROM refresh_tokens WHERE token_hash = ? AND expires_at > ? RETURNING user_id`,
		tokenHash, now,
	).Scan(&userID)
	if errors.Is(err, sql.ErrNoRows) {
		_, _ = s.db.Exec(`DELETE FROM refresh_tokens WHERE token_hash = ?`, tokenHash)
		return 0, ErrNotFound
	}
	if err != nil {
		return 0, err
	}
	return userID, nil
}

func (s *Store) DeleteRefreshToken(tokenHash string) error {
	_, err := s.db.Exec(`DELETE FROM refresh_tokens WHERE token_hash = ?`, tokenHash)
	return err
}

func (s *Store) DeleteRefreshTokensByUser(userID int64) error {
	_, err := s.db.Exec(`DELETE FROM refresh_tokens WHERE user_id = ?`, userID)
	return err
}

func (s *Store) CleanupExpiredRecords() {
	now := time.Now().Unix()
	_, _ = s.db.Exec(`DELETE FROM refresh_tokens WHERE expires_at <= ?`, now)
	_, _ = s.db.Exec(`DELETE FROM pair_assist_codes WHERE expires_at <= ? OR used_at > 0`, now)
}

// --- Invite codes ---

func (s *Store) CreateInviteCode(code string, createdBy int64, maxUses int, expiresAt int64) (*InviteCode, error) {
	now := time.Now().Unix()
	if maxUses <= 0 {
		maxUses = 1
	}
	_, err := s.db.Exec(
		`INSERT INTO invite_codes(code, created_by, max_uses, used_count, expires_at, created_at) VALUES(?, ?, ?, 0, ?, ?)`,
		code, createdBy, maxUses, expiresAt, now,
	)
	if err != nil {
		return nil, err
	}
	return &InviteCode{Code: code, CreatedBy: createdBy, MaxUses: maxUses, ExpiresAt: expiresAt, CreatedAt: now}, nil
}

func (s *Store) UseInviteCode(code string) error {
	now := time.Now().Unix()
	res, err := s.db.Exec(
		`UPDATE invite_codes SET used_count = used_count + 1
		 WHERE code = ? AND used_count < max_uses AND (expires_at = 0 OR expires_at > ?)`,
		code, now,
	)
	if err != nil {
		return err
	}
	n, _ := res.RowsAffected()
	if n == 0 {
		return ErrNotFound
	}
	return nil
}

func (s *Store) ReleaseInviteCode(code string) {
	_, _ = s.db.Exec(`UPDATE invite_codes SET used_count = CASE WHEN used_count > 0 THEN used_count - 1 ELSE 0 END WHERE code = ?`, code)
}

func (s *Store) ListInviteCodes() ([]InviteCode, error) {
	rows, err := s.db.Query(`SELECT code, created_by, max_uses, used_count, expires_at, created_at FROM invite_codes ORDER BY created_at DESC LIMIT 100`)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var out []InviteCode
	for rows.Next() {
		var c InviteCode
		if err := rows.Scan(&c.Code, &c.CreatedBy, &c.MaxUses, &c.UsedCount, &c.ExpiresAt, &c.CreatedAt); err != nil {
			return nil, err
		}
		out = append(out, c)
	}
	return out, nil
}

// --- Devices ---

func defaultRawJSON(raw json.RawMessage, fallback string) string {
	if len(raw) == 0 || string(raw) == "null" {
		return fallback
	}
	return string(raw)
}

const deviceUpsertSQL = `
INSERT INTO devices(
	device_id, owner_user_id, pubkey_ed25519, machine_id, alias, group_name, is_favorite,
	os_type, os_version, gpu_name, monitors_json, lan_ips_json, mac_addrs_json,
	quick_apps_json, thumbnail_path, app_version, encrypted_password, last_seen_at, created_at
) VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
ON CONFLICT(device_id) DO UPDATE SET
	owner_user_id = CASE WHEN excluded.owner_user_id != 0 THEN excluded.owner_user_id ELSE devices.owner_user_id END,
	pubkey_ed25519 = CASE WHEN excluded.pubkey_ed25519 != '' THEN excluded.pubkey_ed25519 ELSE devices.pubkey_ed25519 END,
	machine_id = CASE WHEN excluded.machine_id != '' THEN excluded.machine_id ELSE devices.machine_id END,
	alias = CASE WHEN excluded.alias != '' THEN excluded.alias ELSE devices.alias END,
	os_type = CASE WHEN excluded.os_type != '' THEN excluded.os_type ELSE devices.os_type END,
	os_version = CASE WHEN excluded.os_version != '' THEN excluded.os_version ELSE devices.os_version END,
	gpu_name = CASE WHEN excluded.gpu_name != '' THEN excluded.gpu_name ELSE devices.gpu_name END,
	monitors_json = CASE WHEN excluded.monitors_json != '[]' THEN excluded.monitors_json ELSE devices.monitors_json END,
	lan_ips_json = CASE WHEN excluded.lan_ips_json != '[]' THEN excluded.lan_ips_json ELSE devices.lan_ips_json END,
	mac_addrs_json = CASE WHEN excluded.mac_addrs_json != '[]' THEN excluded.mac_addrs_json ELSE devices.mac_addrs_json END,
	quick_apps_json = CASE WHEN excluded.quick_apps_json != '[]' THEN excluded.quick_apps_json ELSE devices.quick_apps_json END,
	thumbnail_path = CASE WHEN excluded.thumbnail_path != '' THEN excluded.thumbnail_path ELSE devices.thumbnail_path END,
	app_version = CASE WHEN excluded.app_version != '' THEN excluded.app_version ELSE devices.app_version END,
	encrypted_password = CASE WHEN excluded.encrypted_password != '' THEN excluded.encrypted_password ELSE devices.encrypted_password END,
	last_seen_at = excluded.last_seen_at
`

func (s *Store) UpsertDevice(d *Device) error {
	now := time.Now().Unix()
	if d.CreatedAt == 0 {
		d.CreatedAt = now
	}
	if d.LastSeenAt == 0 {
		d.LastSeenAt = now
	}
	if d.GroupName == "" {
		d.GroupName = "默认分组"
	}
	fav := 0
	if d.IsFavorite {
		fav = 1
	}
	_, err := s.db.Exec(deviceUpsertSQL,
		d.DeviceID, d.OwnerUserID, d.PubKeyEd25519, d.MachineID, d.Alias, d.GroupName, fav,
		d.OSType, d.OSVersion, d.GPUName,
		defaultRawJSON(d.Monitors, "[]"),
		defaultRawJSON(d.LANIPs, "[]"),
		defaultRawJSON(d.MACAddrs, "[]"),
		defaultRawJSON(d.QuickApps, "[]"),
		d.ThumbnailPath, d.AppVersion, d.EncryptedPassword, d.LastSeenAt, d.CreatedAt,
	)
	return err
}

// UpsertDeviceByMachine atomically merges any previous rows belonging to the
// same (owner_user_id, machine_id) into d.DeviceID so reinstalling or moving a
// portable client on the same physical PC never creates duplicate device entries.
func (s *Store) UpsertDeviceByMachine(d *Device) ([]string, error) {
	now := time.Now().Unix()
	if d.CreatedAt == 0 {
		d.CreatedAt = now
	}
	if d.LastSeenAt == 0 {
		d.LastSeenAt = now
	}
	if d.GroupName == "" {
		d.GroupName = "默认分组"
	}

	tx, err := s.db.Begin()
	if err != nil {
		return nil, err
	}
	defer func() { _ = tx.Rollback() }()

	var replaced []string
	if d.OwnerUserID > 0 && d.MachineID != "" {
		rows, err := tx.Query(
			`SELECT `+deviceSelectCols+` FROM devices WHERE owner_user_id = ? AND machine_id = ? ORDER BY last_seen_at DESC`,
			d.OwnerUserID, d.MachineID,
		)
		if err != nil {
			return nil, err
		}
		var prev []Device
		for rows.Next() {
			dev, err := scanDevice(rows)
			if err != nil {
				_ = rows.Close()
				return nil, err
			}
			prev = append(prev, *dev)
		}
		_ = rows.Close()

		for _, old := range prev {
			if old.DeviceID == d.DeviceID {
				continue
			}
			replaced = append(replaced, old.DeviceID)
			// Preserve user-customized metadata from the most recently active record of this PC.
			if old.Alias != "" && len(replaced) == 1 {
				d.Alias = old.Alias
			}
			if old.GroupName != "" && old.GroupName != "默认分组" && d.GroupName == "默认分组" {
				d.GroupName = old.GroupName
			}
			if old.IsFavorite {
				d.IsFavorite = true
			}
			if (len(d.QuickApps) == 0 || string(d.QuickApps) == "[]" || string(d.QuickApps) == "null") &&
				len(old.QuickApps) > 0 && string(old.QuickApps) != "[]" && string(old.QuickApps) != "null" {
				d.QuickApps = old.QuickApps
			}
			if d.ThumbnailPath == "" && old.ThumbnailPath != "" {
				d.ThumbnailPath = old.ThumbnailPath
			}
			if old.CreatedAt > 0 && old.CreatedAt < d.CreatedAt {
				d.CreatedAt = old.CreatedAt
			}
		}
		if len(replaced) > 0 {
			if _, err := tx.Exec(
				`DELETE FROM devices WHERE owner_user_id = ? AND machine_id = ? AND device_id != ?`,
				d.OwnerUserID, d.MachineID, d.DeviceID,
			); err != nil {
				return nil, err
			}
		}
	}

	fav := 0
	if d.IsFavorite {
		fav = 1
	}
	if _, err := tx.Exec(deviceUpsertSQL,
		d.DeviceID, d.OwnerUserID, d.PubKeyEd25519, d.MachineID, d.Alias, d.GroupName, fav,
		d.OSType, d.OSVersion, d.GPUName,
		defaultRawJSON(d.Monitors, "[]"),
		defaultRawJSON(d.LANIPs, "[]"),
		defaultRawJSON(d.MACAddrs, "[]"),
		defaultRawJSON(d.QuickApps, "[]"),
		d.ThumbnailPath, d.AppVersion, d.EncryptedPassword, d.LastSeenAt, d.CreatedAt,
	); err != nil {
		return nil, err
	}

	if err := tx.Commit(); err != nil {
		return nil, err
	}
	return replaced, nil
}

func scanDevice(scanner interface{ Scan(dest ...any) error }) (*Device, error) {
	var d Device
	var fav int
	var mon, lan, mac, apps string
	err := scanner.Scan(
		&d.DeviceID, &d.OwnerUserID, &d.PubKeyEd25519, &d.MachineID, &d.Alias, &d.GroupName, &fav,
		&d.OSType, &d.OSVersion, &d.GPUName, &mon, &lan, &mac, &apps,
		&d.ThumbnailPath, &d.AppVersion, &d.EncryptedPassword, &d.LastSeenAt, &d.CreatedAt,
	)
	if err != nil {
		return nil, err
	}
	d.IsFavorite = fav != 0
	d.Monitors = json.RawMessage(mon)
	d.LANIPs = json.RawMessage(lan)
	d.MACAddrs = json.RawMessage(mac)
	d.QuickApps = json.RawMessage(apps)
	return &d, nil
}

const deviceSelectCols = `device_id, owner_user_id, pubkey_ed25519, machine_id, alias, group_name, is_favorite,
	os_type, os_version, gpu_name, monitors_json, lan_ips_json, mac_addrs_json,
	quick_apps_json, thumbnail_path, app_version, encrypted_password, last_seen_at, created_at`

func (s *Store) GetDevice(deviceID string) (*Device, error) {
	d, err := scanDevice(s.db.QueryRow(`SELECT `+deviceSelectCols+` FROM devices WHERE device_id = ?`, deviceID))
	if errors.Is(err, sql.ErrNoRows) {
		return nil, ErrNotFound
	}
	return d, err
}

func (s *Store) ListDevicesByOwner(ownerUserID int64) ([]Device, error) {
	rows, err := s.db.Query(`SELECT `+deviceSelectCols+` FROM devices WHERE owner_user_id = ? ORDER BY is_favorite DESC, last_seen_at DESC`, ownerUserID)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var out []Device
	for rows.Next() {
		d, err := scanDevice(rows)
		if err != nil {
			return nil, err
		}
		out = append(out, *d)
	}
	return out, nil
}

func (s *Store) ListAllDevices(limit int) ([]Device, error) {
	if limit <= 0 {
		limit = 200
	}
	rows, err := s.db.Query(`SELECT `+deviceSelectCols+` FROM devices ORDER BY last_seen_at DESC LIMIT ?`, limit)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var out []Device
	for rows.Next() {
		d, err := scanDevice(rows)
		if err != nil {
			return nil, err
		}
		out = append(out, *d)
	}
	return out, nil
}

func (s *Store) UpdateDeviceMeta(deviceID string, alias, groupName *string, isFav *bool, quickApps json.RawMessage) error {
	d, err := s.GetDevice(deviceID)
	if err != nil {
		return err
	}
	if alias != nil {
		d.Alias = *alias
	}
	if groupName != nil {
		d.GroupName = *groupName
	}
	if isFav != nil {
		d.IsFavorite = *isFav
	}
	if len(quickApps) > 0 && string(quickApps) != "null" {
		d.QuickApps = quickApps
	}
	fav := 0
	if d.IsFavorite {
		fav = 1
	}
	_, err = s.db.Exec(
		`UPDATE devices SET alias = ?, group_name = ?, is_favorite = ?, quick_apps_json = ? WHERE device_id = ?`,
		d.Alias, d.GroupName, fav, defaultRawJSON(d.QuickApps, "[]"), deviceID,
	)
	return err
}

func (s *Store) BindDeviceOwner(deviceID string, ownerUserID int64) error {
	_, err := s.db.Exec(`UPDATE devices SET owner_user_id = ? WHERE device_id = ?`, ownerUserID, deviceID)
	return err
}

func (s *Store) TouchDeviceSeen(deviceID string) error {
	_, err := s.db.Exec(`UPDATE devices SET last_seen_at = ? WHERE device_id = ?`, time.Now().Unix(), deviceID)
	return err
}

func (s *Store) SetDeviceThumbnail(deviceID, path string) error {
	_, err := s.db.Exec(`UPDATE devices SET thumbnail_path = ? WHERE device_id = ?`, path, deviceID)
	return err
}

func (s *Store) SetDeviceEncryptedPassword(deviceID, ciphertext string) error {
	_, err := s.db.Exec(`UPDATE devices SET encrypted_password = ? WHERE device_id = ?`, ciphertext, deviceID)
	return err
}

// QueryCrossDeskPresence checks crossdesk-server's companion SQLite database
// (opened read-only) as a secondary online-status signal for devices registered
// directly on port 9099. Returns false cleanly if path is empty or unreadable.
func QueryCrossDeskPresence(dbPath, deviceID string) bool {
	if dbPath == "" || deviceID == "" {
		return false
	}
	dsn := "file:" + dbPath + "?mode=ro&_pragma=busy_timeout(2000)"
	db, err := sql.Open("sqlite", dsn)
	if err != nil {
		return false
	}
	defer db.Close()
	var online int
	err = db.QueryRow(`SELECT online FROM device_presence WHERE user_id = ? LIMIT 1`, deviceID).Scan(&online)
	if err == nil {
		return online != 0
	}
	// Fallback column naming if schema uses device_id / status.
	err = db.QueryRow(`SELECT online FROM device_presence WHERE device_id = ? LIMIT 1`, deviceID).Scan(&online)
	return err == nil && online != 0
}

func (s *Store) DeleteDevice(deviceID string) error {
	_, err := s.db.Exec(`DELETE FROM devices WHERE device_id = ?`, deviceID)
	return err
}

func excludedKeys(deviceID, machineID string) []string {
	var keys []string
	if m := strings.TrimSpace(machineID); m != "" {
		keys = append(keys, "m:"+m)
	}
	if d := strings.TrimSpace(deviceID); d != "" {
		keys = append(keys, "d:"+d)
	}
	return keys
}

func (s *Store) AddExcludedDevice(ownerUserID int64, deviceID, machineID string) error {
	if ownerUserID <= 0 {
		return nil
	}
	now := time.Now().Unix()
	for _, k := range excludedKeys(deviceID, machineID) {
		if _, err := s.db.Exec(
			`INSERT INTO excluded_devices(owner_user_id, device_key, excluded_at)
			 VALUES(?, ?, ?)
			 ON CONFLICT(owner_user_id, device_key) DO UPDATE SET excluded_at = excluded.excluded_at`,
			ownerUserID, k, now,
		); err != nil {
			return err
		}
	}
	return nil
}

func (s *Store) IsDeviceExcluded(ownerUserID int64, deviceID, machineID string) (bool, error) {
	if ownerUserID <= 0 {
		return false, nil
	}
	for _, k := range excludedKeys(deviceID, machineID) {
		var exists int
		err := s.db.QueryRow(
			`SELECT 1 FROM excluded_devices WHERE owner_user_id = ? AND device_key = ? LIMIT 1`,
			ownerUserID, k,
		).Scan(&exists)
		if err == nil && exists == 1 {
			return true, nil
		}
		if err != nil && !errors.Is(err, sql.ErrNoRows) {
			return false, err
		}
	}
	return false, nil
}

func (s *Store) ClearExcludedDevice(ownerUserID int64, deviceID, machineID string) error {
	if ownerUserID <= 0 {
		return nil
	}
	for _, k := range excludedKeys(deviceID, machineID) {
		if _, err := s.db.Exec(
			`DELETE FROM excluded_devices WHERE owner_user_id = ? AND device_key = ?`,
			ownerUserID, k,
		); err != nil {
			return err
		}
	}
	return nil
}

// --- Pair & Assist Codes ---

func (s *Store) CreatePairAssistCode(c *PairAssistCode) error {
	if c.CreatedAt == 0 {
		c.CreatedAt = time.Now().Unix()
	}
	_, err := s.db.Exec(
		`INSERT INTO pair_assist_codes(code, kind, creator_user_id, target_device_id, permissions_mask, ephemeral_password, expires_at, used_at, created_at)
		 VALUES(?, ?, ?, ?, ?, ?, ?, 0, ?)`,
		c.Code, c.Kind, c.CreatorUserID, c.TargetDeviceID, c.PermissionsMask, c.EphemeralPassword, c.ExpiresAt, c.CreatedAt,
	)
	return err
}

func (s *Store) RedeemPairAssistCode(code string, consume bool) (*PairAssistCode, error) {
	now := time.Now().Unix()
	if consume {
		var c PairAssistCode
		err := s.db.QueryRow(
			`UPDATE pair_assist_codes SET used_at = ?
			 WHERE code = ? AND used_at = 0 AND expires_at > ?
			 RETURNING code, kind, creator_user_id, target_device_id, permissions_mask, ephemeral_password, expires_at, used_at, created_at`,
			now, code, now,
		).Scan(&c.Code, &c.Kind, &c.CreatorUserID, &c.TargetDeviceID, &c.PermissionsMask, &c.EphemeralPassword, &c.ExpiresAt, &c.UsedAt, &c.CreatedAt)
		if errors.Is(err, sql.ErrNoRows) {
			return nil, ErrNotFound
		}
		if err != nil {
			return nil, err
		}
		return &c, nil
	}
	var c PairAssistCode
	err := s.db.QueryRow(
		`SELECT code, kind, creator_user_id, target_device_id, permissions_mask, ephemeral_password, expires_at, used_at, created_at
		 FROM pair_assist_codes WHERE code = ? AND used_at = 0 AND expires_at > ?`,
		code, now,
	).Scan(&c.Code, &c.Kind, &c.CreatorUserID, &c.TargetDeviceID, &c.PermissionsMask, &c.EphemeralPassword, &c.ExpiresAt, &c.UsedAt, &c.CreatedAt)
	if errors.Is(err, sql.ErrNoRows) {
		return nil, ErrNotFound
	}
	if err != nil {
		return nil, err
	}
	return &c, nil
}

// --- Session Logs ---

func (s *Store) LogSessionStart(controllerID, targetID, mode, transport string) (int64, error) {
	res, err := s.db.Exec(
		`INSERT INTO session_logs(controller_device_id, target_device_id, mode, transport, started_at) VALUES(?, ?, ?, ?, ?)`,
		controllerID, targetID, mode, transport, time.Now().Unix(),
	)
	if err != nil {
		return 0, err
	}
	id, _ := res.LastInsertId()
	return id, nil
}

func (s *Store) LogSessionEnd(id int64, transport string) error {
	_, err := s.db.Exec(
		`UPDATE session_logs SET ended_at = ?, transport = CASE WHEN ? != '' THEN ? ELSE transport END WHERE id = ?`,
		time.Now().Unix(), transport, transport, id,
	)
	return err
}

func (s *Store) ListSessionLogs(limit int) ([]SessionLog, error) {
	if limit <= 0 {
		limit = 50
	}
	rows, err := s.db.Query(
		`SELECT id, controller_device_id, target_device_id, mode, transport, started_at, ended_at
		 FROM session_logs ORDER BY started_at DESC LIMIT ?`, limit,
	)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var out []SessionLog
	for rows.Next() {
		var l SessionLog
		if err := rows.Scan(&l.ID, &l.ControllerDeviceID, &l.TargetDeviceID, &l.Mode, &l.Transport, &l.StartedAt, &l.EndedAt); err != nil {
			return nil, err
		}
		out = append(out, l)
	}
	return out, nil
}

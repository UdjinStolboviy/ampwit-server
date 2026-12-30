package server

import (
	"crypto/sha256"
	"database/sql"
	"encoding/hex"
	"fmt"
	"io"
	"log"
	"net/http"
	"os"
	"path/filepath"
	"slices"
	"strings"
)

// State is what a phone knows about its person: ratings, history, playlists of its own, equalisers. We only keep it: the
// phones of one person read each other's and merge them, so a new phone gets back what a lost one had. Several people
// share a server, hence Device.Person: a link made for "my own phone" passes it on, every other link starts a new one.

const (
	maxState  = 8 << 20
	stateDays = 400 // after this a phone that never came back is forgotten
	backups   = 7
	backupDir = "backup"
)

func (s *Server) stateRoutes() {
	s.on("GET /v1/state", Listen, func(w http.ResponseWriter, r *http.Request, d *Device) (any, error) {
		rows, err := s.db.Query("SELECT device, name, sha256, length(body), at FROM state WHERE person = ? AND device <> ? ORDER BY at DESC", d.Person, d.ID)
		if err != nil {
			return nil, err
		}
		defer rows.Close()
		type state struct {
			Device string `json:"device"`
			Name   string `json:"name"`
			Sha256 string `json:"sha256"`
			Size   int64  `json:"size"`
			At     int64  `json:"at"`
		}
		out := []state{}
		for rows.Next() {
			var x state
			if err = rows.Scan(&x.Device, &x.Name, &x.Sha256, &x.Size, &x.At); err != nil {
				return nil, err
			}
			out = append(out, x)
		}
		return out, rows.Err()
	})
	s.on("GET /v1/state/{sha}", Listen, func(w http.ResponseWriter, r *http.Request, d *Device) (any, error) {
		var b []byte
		if err := s.db.QueryRow("SELECT body FROM state WHERE person = ? AND sha256 = ? LIMIT 1", d.Person, r.PathValue("sha")).Scan(&b); err == sql.ErrNoRows {
			return nil, missing
		} else if err != nil {
			return nil, err
		}
		w.Header().Set("Content-Type", "application/json; charset=utf-8")
		w.Header().Set("Cache-Control", "no-store")
		w.Write(b)
		return nil, nil
	})
	// The address names the SHA-256, so the signature covers the body without hashing it twice (see who).
	s.on("PUT /v1/state/{sha}", Listen, func(w http.ResponseWriter, r *http.Request, d *Device) (any, error) {
		b, err := io.ReadAll(io.LimitReader(r.Body, maxState+1))
		if err != nil {
			return nil, bad
		}
		if len(b) > maxState {
			return nil, failure{413, "too large"}
		}
		if h := sha256.Sum256(b); hex.EncodeToString(h[:]) != r.PathValue("sha") {
			return nil, failure{422, "damaged on the way"}
		}
		_, err = s.db.Exec("INSERT OR REPLACE INTO state VALUES (?, ?, ?, ?, ?, ?)", d.ID, d.Person, d.Name, r.PathValue("sha"), s.now().Unix(), b)
		return map[string]any{}, err
	})
	// "Erase everything" on the phone.
	s.on("DELETE /v1/state", Listen, func(w http.ResponseWriter, r *http.Request, d *Device) (any, error) {
		_, err := s.db.Exec("DELETE FROM state WHERE device = ?", d.ID)
		return map[string]any{}, err
	})
}

// backup writes one copy of the database a day and keeps a week of them. Music, covers and tags are files anyway.
func (s *Server) backup() {
	dir := filepath.Join(s.cfg.Data, backupDir)
	to := filepath.Join(dir, "ampwit-"+s.now().Format("2006-01-02")+".db")
	if _, err := os.Stat(to); err == nil {
		return
	}
	if err := func() error {
		if err := os.MkdirAll(dir, 0o700); err != nil {
			return err
		}
		part := to + ".part"
		os.Remove(part)
		if _, err := s.db.Exec("VACUUM INTO ?", part); err != nil {
			os.Remove(part)
			return err
		}
		os.Chmod(part, 0o600) // keys of the devices are inside
		return os.Rename(part, to)
	}(); err != nil {
		log.Printf("backup: %v", err)
		return
	}
	var old []string
	list, _ := os.ReadDir(dir)
	for _, e := range list {
		if n := e.Name(); strings.HasPrefix(n, "ampwit-") && strings.HasSuffix(n, ".db") {
			old = append(old, n)
		}
	}
	slices.Sort(old)
	for _, n := range old[:max(0, len(old)-backups)] {
		os.Remove(filepath.Join(dir, n))
	}
}

// addColumns brings a database of an earlier version up to date.
func addColumns(db *sql.DB) error {
	for _, t := range []string{"devices", "links"} {
		var n int
		if err := db.QueryRow("SELECT COUNT(*) FROM pragma_table_info(?) WHERE name = 'person'", t).Scan(&n); err != nil {
			return err
		}
		if n > 0 {
			continue
		}
		if _, err := db.Exec(fmt.Sprintf("ALTER TABLE %s ADD COLUMN person TEXT NOT NULL DEFAULT ''", t)); err != nil {
			return err
		}
		if t == "devices" {
			// Nobody said whose they are: each is on its own.
			if _, err := db.Exec("UPDATE devices SET person = id"); err != nil {
				return err
			}
		}
	}
	return nil
}

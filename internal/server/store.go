package server

import (
	"database/sql"
	"fmt"
	"path/filepath"

	_ "modernc.org/sqlite"
)

// Every library row carries `rev`: the value of the global counter when it last changed. Clients ask only for what is newer.
const schema = `
CREATE TABLE IF NOT EXISTS meta (k TEXT PRIMARY KEY, v TEXT NOT NULL) WITHOUT ROWID;
CREATE TABLE IF NOT EXISTS devices (
  id TEXT PRIMARY KEY, name TEXT NOT NULL, kind TEXT NOT NULL, role TEXT NOT NULL,
  key BLOB NOT NULL, created INTEGER NOT NULL, seen INTEGER NOT NULL
) WITHOUT ROWID;
CREATE TABLE IF NOT EXISTS links (hash TEXT PRIMARY KEY, role TEXT NOT NULL, expires INTEGER NOT NULL, once INTEGER NOT NULL) WITHOUT ROWID;
CREATE TABLE IF NOT EXISTS tracks (
  id TEXT PRIMARY KEY, root TEXT NOT NULL, path TEXT NOT NULL, size INTEGER NOT NULL, mtime INTEGER NOT NULL, sha256 TEXT NOT NULL,
  title TEXT NOT NULL, artist TEXT NOT NULL, album_artist TEXT NOT NULL, album TEXT NOT NULL, composer TEXT NOT NULL, genre TEXT NOT NULL, comment TEXT NOT NULL,
  year INTEGER NOT NULL, track_no INTEGER NOT NULL, disc_no INTEGER NOT NULL, lyrics TEXT NOT NULL,
  format TEXT NOT NULL, rate INTEGER NOT NULL, bits INTEGER NOT NULL, channels INTEGER NOT NULL, kbps INTEGER NOT NULL, lossless INTEGER NOT NULL, duration_ms INTEGER NOT NULL,
  track_db REAL, album_db REAL, peak REAL NOT NULL, cover TEXT NOT NULL, error INTEGER NOT NULL,
  created INTEGER NOT NULL, gone INTEGER NOT NULL, rev INTEGER NOT NULL,
  UNIQUE (root, path)
);
CREATE INDEX IF NOT EXISTS tracks_sha ON tracks (sha256);
CREATE INDEX IF NOT EXISTS tracks_rev ON tracks (rev);
CREATE TABLE IF NOT EXISTS edits (id TEXT PRIMARY KEY, json TEXT NOT NULL) WITHOUT ROWID; -- for files we may not or cannot write
CREATE TABLE IF NOT EXISTS was (sha256 TEXT PRIMARY KEY, id TEXT NOT NULL) WITHOUT ROWID; -- content before we or somebody else changed its tags: the same original is not taken twice
CREATE TABLE IF NOT EXISTS state (device TEXT PRIMARY KEY, person TEXT NOT NULL, name TEXT NOT NULL, sha256 TEXT NOT NULL, at INTEGER NOT NULL, body BLOB NOT NULL);
CREATE TABLE IF NOT EXISTS stars (person TEXT NOT NULL, id TEXT NOT NULL, at INTEGER NOT NULL, PRIMARY KEY (person, id)) WITHOUT ROWID; -- from other players
CREATE TABLE IF NOT EXISTS trash (id TEXT PRIMARY KEY, path TEXT NOT NULL, at INTEGER NOT NULL) WITHOUT ROWID;
CREATE TABLE IF NOT EXISTS playlists (id TEXT PRIMARY KEY, name TEXT NOT NULL, items TEXT NOT NULL, updated INTEGER NOT NULL, gone INTEGER NOT NULL, rev INTEGER NOT NULL);
`

func openStore(dir string) (*sql.DB, error) {
	db, err := sql.Open("sqlite", "file:"+filepath.ToSlash(filepath.Join(dir, "ampwit.db"))+"?_pragma=journal_mode(WAL)&_pragma=synchronous(NORMAL)&_pragma=busy_timeout(10000)&_pragma=foreign_keys(1)&_txlock=immediate")
	if err != nil {
		return nil, err
	}
	db.SetMaxOpenConns(4)
	if _, err = db.Exec(schema); err == nil {
		err = addColumns(db)
	}
	if err != nil {
		db.Close()
		return nil, fmt.Errorf("database: %w", err)
	}
	return db, nil
}

func getMeta(db *sql.DB, k string) (v string, err error) {
	if err = db.QueryRow("SELECT v FROM meta WHERE k = ?", k).Scan(&v); err == sql.ErrNoRows {
		err = nil
	}
	return
}

// change runs f in a transaction with the next revision number.
func change(db *sql.DB, f func(tx *sql.Tx, rev int64) error) error {
	tx, err := db.Begin()
	if err != nil {
		return err
	}
	defer tx.Rollback()
	var rev int64
	if err = tx.QueryRow("INSERT INTO meta VALUES ('rev', '1') ON CONFLICT (k) DO UPDATE SET v = CAST(v AS INTEGER) + 1 RETURNING CAST(v AS INTEGER)").Scan(&rev); err != nil {
		return err
	}
	if err = f(tx, rev); err != nil {
		return err
	}
	return tx.Commit()
}

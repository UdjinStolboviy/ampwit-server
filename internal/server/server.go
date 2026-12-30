// Package server is the Ampwit Server itself: library, access and HTTP API.
package server

import (
	"compress/gzip"
	"context"
	"crypto/sha256"
	"database/sql"
	"encoding/base64"
	"encoding/json"
	"errors"
	"fmt"
	"io/fs"
	"log"
	"mime"
	"net"
	"net/http"
	"os"
	"path"
	"path/filepath"
	"regexp"
	"slices"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"time"

	"github.com/skip2/go-qrcode"

	"ampwit-server/internal/codecs"
	"ampwit-server/internal/web"
)

const Version = "0.1.0"

// webTag changes with any file of the page.
var webTag = func() string {
	h := sha256.New()
	fs.WalkDir(web.Files, ".", func(p string, d fs.DirEntry, err error) error {
		if err == nil && !d.IsDir() {
			b, _ := web.Files.ReadFile(p)
			fmt.Fprintf(h, "%s %d ", p, len(b))
			h.Write(b)
		}
		return err
	})
	return fmt.Sprintf(`"%x"`, h.Sum(nil)[:12])
}()

type Config struct {
	Data  string   // database, covers
	Music string   // our folder, writable
	Extra []string // existing collections, read-only
	Name  string
	// Addresses returns every address a phone may try, home first.
	Addresses func() []string
	Now       func() time.Time
}

type Track struct {
	ID          string   `json:"id"`
	Root        string   `json:"root"`
	Path        string   `json:"path"`
	Size        int64    `json:"size"`
	Sha256      string   `json:"sha256"`
	Title       string   `json:"title"`
	Artist      string   `json:"artist"`
	AlbumArtist string   `json:"album_artist"`
	Album       string   `json:"album"`
	Composer    string   `json:"composer"`
	Genre       string   `json:"genre"`
	Comment     string   `json:"comment"`
	Year        int      `json:"year"`
	TrackNo     int      `json:"track_no"`
	DiscNo      int      `json:"disc_no"`
	HasLyrics   bool     `json:"has_lyrics"`
	Lyrics      string   `json:"-"`
	Format      string   `json:"format"`
	Rate        int      `json:"sample_rate"`
	Bits        int      `json:"bit_depth"`
	Channels    int      `json:"channels"`
	Kbps        int      `json:"bitrate_kbps"`
	Lossless    bool     `json:"lossless"`
	DurationMs  int64    `json:"duration_ms"`
	TrackDb     *float64 `json:"replaygain_track_db"`
	AlbumDb     *float64 `json:"replaygain_album_db"`
	Peak        float64  `json:"peak"`
	Cover       string   `json:"cover"`
	Error       bool     `json:"error"`
	Created     int64    `json:"created"`
	mtime       int64
}
type Playlist struct {
	ID      string   `json:"id"`
	Name    string   `json:"name"`
	Items   []string `json:"items"`
	Updated int64    `json:"updated"`
}

type Server struct {
	cfg      Config
	db       *sql.DB
	codecs   *codecs.Codecs
	roots    []*Root
	covers   string
	access   *access
	scanMu   sync.Mutex
	rescan   chan struct{}
	progress atomic.Pointer[Progress]
	mirrorMu sync.Mutex
	filesMu  sync.Mutex // moving and rewriting our own files
	webMu    sync.Mutex
	trimMu   sync.Mutex
	coverMu  sync.Mutex
	uploads  string
	web      string
	id       string
	mux      *http.ServeMux

	compactMu   sync.Mutex
	compacts    map[string]*compactJob // by the original's SHA-256
	compactTurn chan struct{}
	compactJobs sync.WaitGroup
	compactWait time.Duration
	sub         subsonic
	life        context.Context
	end         context.CancelFunc
}

func New(cfg Config, c *codecs.Codecs) (*Server, error) {
	if cfg.Now == nil {
		cfg.Now = time.Now
	}
	if cfg.Addresses == nil {
		cfg.Addresses = func() []string { return nil }
	}
	s := &Server{cfg: cfg, codecs: c, covers: filepath.Join(cfg.Data, "covers"), uploads: filepath.Join(cfg.Data, "uploads"), web: filepath.Join(cfg.Data, "web"), rescan: make(chan struct{}, 1),
		compacts: map[string]*compactJob{}, compactTurn: make(chan struct{}, 1), compactWait: 20 * time.Second}
	s.life, s.end = context.WithCancel(context.Background())
	for _, d := range []string{cfg.Data, s.covers, s.uploads, s.web} {
		if err := os.MkdirAll(d, 0o700); err != nil {
			return nil, err
		}
	}
	if err := os.MkdirAll(cfg.Music, 0o755); err != nil {
		return nil, err
	}
	for i, d := range append([]string{cfg.Music}, cfg.Extra...) {
		abs, err := filepath.Abs(d)
		if err != nil {
			return nil, err
		}
		r, err := os.OpenRoot(abs)
		if err != nil {
			return nil, err
		}
		name := "music"
		if i > 0 {
			name = "extra:" + abs
		}
		s.roots = append(s.roots, &Root{Name: name, Dir: abs, fs: r})
	}
	var err error
	if s.db, err = openStore(cfg.Data); err != nil {
		return nil, err
	}
	s.access = &access{db: s.db, now: cfg.Now, asks: map[string]*ask{}}
	if s.id, err = getMeta(s.db, "id"); err == nil && s.id == "" {
		s.id = token(12)
		_, err = s.db.Exec("INSERT INTO meta VALUES ('id', ?)", s.id)
	}
	if err != nil {
		return nil, err
	}
	s.routes()
	return s, nil
}
func (s *Server) now() time.Time { return s.cfg.Now() }
func (s *Server) ID() string     { return s.id }
func (s *Server) Close() error {
	s.end()
	s.compactJobs.Wait()
	for _, r := range s.roots {
		r.fs.Close()
	}
	return s.db.Close()
}

// OwnerLink returns the key for a first (or a forgotten) owner.
func (s *Server) OwnerLink() (string, error) { return s.access.link(Owner, console, true) }
func (s *Server) HasOwner() (bool, error)    { return s.access.hasOwner() }

// ── HTTP ──

type failure struct {
	code int
	text string
}

func (f failure) Error() string { return f.text }

var (
	missing = failure{404, "not found"}
	bad     = failure{400, "bad request"}
)

func reply(w http.ResponseWriter, code int, v any) {
	w.Header().Set("Content-Type", "application/json; charset=utf-8")
	w.Header().Set("Cache-Control", "no-store")
	w.WriteHeader(code)
	json.NewEncoder(w).Encode(v)
}
func (s *Server) fail(w http.ResponseWriter, err error) {
	var f failure
	switch {
	case errors.As(err, &f):
	case errors.Is(err, errDenied):
		f = failure{401, "denied"}
	default:
		log.Print(err)
		f = failure{500, "server error"}
	}
	reply(w, f.code, map[string]string{"error": f.text})
}
func read(r *http.Request, v any) error {
	d := json.NewDecoder(http.MaxBytesReader(nil, r.Body, 1<<20))
	if d.Decode(v) != nil {
		return bad
	}
	return nil
}

type handler func(w http.ResponseWriter, r *http.Request, d *Device) (any, error)

func (s *Server) on(pattern string, need Role, f handler) {
	s.mux.HandleFunc(pattern, func(w http.ResponseWriter, r *http.Request) {
		var d *Device
		if need != "" {
			var err error
			if d, err = s.access.who(r); err != nil {
				s.fail(w, err)
				return
			}
			if rank[d.Role] < rank[need] {
				s.fail(w, failure{403, "not allowed"})
				return
			}
		}
		v, err := f(w, r, d)
		if err != nil {
			s.fail(w, err)
		} else if v != nil {
			reply(w, 200, v)
		}
	})
}

func (s *Server) ServeHTTP(w http.ResponseWriter, r *http.Request) {
	h := w.Header()
	h.Set("X-Content-Type-Options", "nosniff")
	h.Set("Referrer-Policy", "no-referrer")
	h.Set("X-Frame-Options", "DENY")
	h.Set("Content-Security-Policy", "default-src 'self'; img-src 'self' blob: data:; media-src 'self' blob:; object-src 'none'; base-uri 'none'; form-action 'self'; frame-ancestors 'none'")
	s.mux.ServeHTTP(w, r)
}

func (s *Server) welcome(d *Device) map[string]any {
	return map[string]any{"server": s.id, "name": s.cfg.Name, "addresses": s.addresses(), "time": s.now().Unix(), "device": d.ID, "role": d.Role, "key": base64.RawURLEncoding.EncodeToString(d.key)}
}

// addresses lists where a phone may look for us: at home first, https (outside) last.
func (s *Server) addresses() []string {
	var known []string
	if v, _ := getMeta(s.db, "origins"); v != "" {
		json.Unmarshal([]byte(v), &known)
	}
	home, out := []string{}, []string{}
	for _, a := range append(s.cfg.Addresses(), known...) {
		if slices.Contains(home, a) || slices.Contains(out, a) {
			continue
		}
		if strings.HasPrefix(a, "https://") {
			out = append(out, a)
		} else {
			home = append(home, a)
		}
	}
	return append(home, out...)
}
func (s *Server) remember(r *http.Request) error {
	host, _, err := net.SplitHostPort(r.Host)
	if err != nil {
		host = r.Host
	}
	if ip := net.ParseIP(host); host == "localhost" || (ip != nil && ip.IsLoopback()) || !goodHost.MatchString(r.Host) {
		return nil
	}
	origin := origin(r)
	var known []string
	v, err := getMeta(s.db, "origins")
	if err != nil {
		return err
	}
	if v != "" {
		json.Unmarshal([]byte(v), &known)
	}
	if slices.Contains(known, origin) {
		return nil
	}
	if known = append(known, origin); len(known) > 4 {
		known = known[1:]
	}
	b, _ := json.Marshal(known)
	_, err = s.db.Exec("INSERT OR REPLACE INTO meta VALUES ('origins', ?)", string(b))
	return err
}

func origin(r *http.Request) string {
	if r.TLS != nil || r.Header.Get("X-Forwarded-Proto") == "https" {
		return "https://" + r.Host
	}
	return "http://" + r.Host
}

var goodHost = regexp.MustCompile(`^[\w.\[\]:-]{1,255}$`)
var hexName = regexp.MustCompile(`^[0-9a-f]{64}$`)

func (s *Server) routes() {
	s.mux = http.NewServeMux()
	// Public: who is here, and the two ways in.
	s.on("GET /v1/hello", "", func(w http.ResponseWriter, r *http.Request, _ *Device) (any, error) {
		return map[string]any{"app": "ampwit", "server": s.id, "name": s.cfg.Name, "version": Version, "time": s.now().Unix()}, nil
	})
	s.on("POST /v1/claim", "", func(w http.ResponseWriter, r *http.Request, _ *Device) (any, error) {
		var b struct{ Link, Name, Kind string }
		if err := read(r, &b); err != nil {
			return nil, err
		}
		d, err := s.access.claim(b.Link, b.Name, b.Kind)
		if err != nil {
			return nil, err
		}
		out := s.welcome(d)
		if d.Kind == "web" {
			// Page scripts never see the key.
			delete(out, "key")
			http.SetCookie(w, &http.Cookie{Name: cookieName, Value: d.ID + "." + base64.RawURLEncoding.EncodeToString(d.key), Path: "/", MaxAge: 400 * 86400, HttpOnly: true, SameSite: http.SameSiteStrictMode, Secure: r.TLS != nil || r.Header.Get("X-Forwarded-Proto") == "https"})
		}
		return out, nil
	})
	s.on("POST /v1/ask", "", func(w http.ResponseWriter, r *http.Request, _ *Device) (any, error) {
		var b struct{ Name string }
		if err := read(r, &b); err != nil {
			return nil, err
		}
		// Before there is an owner nobody could answer.
		if ok, err := s.HasOwner(); err != nil {
			return nil, err
		} else if !ok {
			return nil, failure{409, "no owner yet"}
		}
		x := s.access.newAsk(b.Name)
		if x == nil {
			return nil, failure{429, "too many requests"}
		}
		return map[string]any{"id": x.id, "secret": x.secret, "code": x.code, "expires": x.expires.Unix()}, nil
	})
	s.on("POST /v1/ask/{id}", "", func(w http.ResponseWriter, r *http.Request, _ *Device) (any, error) {
		var b struct{ Secret string }
		if err := read(r, &b); err != nil {
			return nil, err
		}
		d, denied := s.access.take(r.PathValue("id"), b.Secret)
		if denied {
			return nil, failure{403, "not allowed"}
		}
		if d == nil {
			return map[string]any{"waiting": true}, nil
		}
		return s.welcome(d), nil
	})

	// Devices.
	s.on("GET /v1/me", Listen, func(w http.ResponseWriter, r *http.Request, d *Device) (any, error) {
		out := s.welcome(d)
		delete(out, "key")
		return out, nil
	})
	s.on("POST /v1/links", Listen, func(w http.ResponseWriter, r *http.Request, d *Device) (any, error) {
		// Mine: one more device of the same person, who may do what they may already. Inviting others is for owners.
		var b struct {
			Role Role
			Mine bool
		}
		if err := read(r, &b); err != nil {
			return nil, err
		}
		person := ""
		if b.Mine {
			b.Role, person = d.Role, d.Person
		} else if d.Role != Owner {
			return nil, failure{403, "not allowed"}
		}
		if rank[b.Role] == 0 {
			return nil, bad
		}
		// The address the owner's browser uses certainly works, even when we sit inside a container and cannot know it.
		if d.Role == Owner {
			if err := s.remember(r); err != nil {
				return nil, err
			}
		}
		k, err := s.access.link(b.Role, person, false)
		if err != nil {
			return nil, err
		}
		// The first link uses the address that brought the owner here, unless it means "this computer".
		all := s.addresses()
		if i := slices.Index(all, origin(r)); i > 0 {
			all = append([]string{all[i]}, slices.Delete(slices.Clone(all), i, i+1)...)
		}
		type link struct {
			URL string `json:"url"`
			QR  []byte `json:"qr"`
		}
		links := []link{}
		for _, a := range all[:min(len(all), 6)] {
			l := link{URL: a + "/#" + k}
			if l.QR, err = qrcode.Encode(l.URL, qrcode.Medium, 440); err != nil {
				return nil, err
			}
			links = append(links, l)
		}
		return map[string]any{"key": k, "links": links, "expires": s.now().Add(linkLife).Unix()}, nil
	})
	s.on("GET /v1/asks", Owner, func(w http.ResponseWriter, r *http.Request, _ *Device) (any, error) {
		out := []map[string]any{}
		s.access.mu.Lock()
		defer s.access.mu.Unlock()
		for _, x := range s.access.asks {
			if x.device == nil && !x.denied && s.now().Before(x.expires) {
				out = append(out, map[string]any{"id": x.id, "name": x.name, "code": x.code, "expires": x.expires.Unix()})
			}
		}
		return out, nil
	})
	s.on("POST /v1/asks/{id}", Owner, func(w http.ResponseWriter, r *http.Request, d *Device) (any, error) {
		var b struct {
			Role Role
			Mine bool
		}
		if err := read(r, &b); err != nil {
			return nil, err
		}
		person := ""
		if b.Mine {
			b.Role, person = d.Role, d.Person
		}
		if err := s.access.answer(r.PathValue("id"), b.Role, person); err != nil && err != errDenied {
			return nil, err
		} else if err != nil {
			return nil, missing
		}
		return map[string]any{}, nil
	})
	s.on("GET /v1/devices", Owner, func(w http.ResponseWriter, r *http.Request, _ *Device) (any, error) {
		rows, err := s.db.Query("SELECT id, name, kind, role, created, seen FROM devices ORDER BY created")
		if err != nil {
			return nil, err
		}
		defer rows.Close()
		out := []Device{}
		for rows.Next() {
			var x Device
			if err = rows.Scan(&x.ID, &x.Name, &x.Kind, &x.Role, &x.Created, &x.Seen); err != nil {
				return nil, err
			}
			out = append(out, x)
		}
		return out, rows.Err()
	})
	s.on("DELETE /v1/devices/{id}", Listen, func(w http.ResponseWriter, r *http.Request, d *Device) (any, error) {
		// Anyone may leave; removing others is for owners.
		if id := r.PathValue("id"); id != d.ID && d.Role != Owner {
			return nil, failure{403, "not allowed"}
		} else if _, err := s.db.Exec("DELETE FROM devices WHERE id = ?", id); err != nil {
			return nil, err
		}
		return map[string]any{}, nil
	})

	// Library.
	s.on("GET /v1/library", Listen, func(w http.ResponseWriter, r *http.Request, _ *Device) (any, error) {
		since, _ := strconv.ParseInt(r.URL.Query().Get("since"), 10, 64)
		l, err := s.library(since)
		if err != nil || !strings.Contains(r.Header.Get("Accept-Encoding"), "gzip") || len(l.Tracks) < 20 {
			return l, err
		}
		h := w.Header()
		h.Set("Content-Type", "application/json; charset=utf-8")
		h.Set("Cache-Control", "no-store")
		h.Set("Content-Encoding", "gzip")
		z, _ := gzip.NewWriterLevel(w, gzip.BestSpeed)
		json.NewEncoder(z).Encode(l)
		z.Close()
		return nil, nil
	})
	s.on("POST /v1/scan", Add, func(w http.ResponseWriter, r *http.Request, _ *Device) (any, error) {
		select {
		case s.rescan <- struct{}{}:
		default:
		}
		return map[string]any{}, nil
	})
	s.on("GET /v1/tracks/{id}/lyrics", Listen, func(w http.ResponseWriter, r *http.Request, _ *Device) (any, error) {
		var t string
		if err := s.db.QueryRow("SELECT lyrics FROM tracks WHERE id = ? AND gone = 0", r.PathValue("id")).Scan(&t); err == sql.ErrNoRows {
			return nil, missing
		} else if err != nil {
			return nil, err
		}
		return map[string]string{"text": t}, nil
	})
	s.on("GET /v1/files/{sha}", Listen, s.file)
	s.on("GET /v1/covers/{sha}", Listen, func(w http.ResponseWriter, r *http.Request, _ *Device) (any, error) {
		n := r.PathValue("sha")
		if !hexName.MatchString(n) {
			return nil, missing
		}
		name := filepath.Join(s.covers, n)
		if size, _ := strconv.Atoi(r.URL.Query().Get("size")); size > 0 {
			name = s.smallCover(name)
		}
		f, err := os.Open(name)
		if err != nil {
			return nil, missing
		}
		defer f.Close()
		w.Header().Set("Cache-Control", "private, max-age=31536000, immutable")
		w.Header().Set("ETag", `"`+n+`"`)
		http.ServeContent(w, r, "", time.Time{}, f)
		return nil, nil
	})

	// Playlists.
	s.on("PUT /v1/playlists/{id}", Add, s.savePlaylist)
	s.on("DELETE /v1/playlists/{id}", Add, func(w http.ResponseWriter, r *http.Request, _ *Device) (any, error) {
		return map[string]any{}, s.dropPlaylist(r.PathValue("id"))
	})
	s.editRoutes()
	s.compactRoutes()
	s.stateRoutes()
	s.subsonicRoutes()
	s.playRoutes()
	files := http.FileServerFS(web.Files)
	s.mux.HandleFunc("/", func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Cache-Control", "no-cache")
		w.Header().Set("ETag", webTag)
		files.ServeHTTP(w, r)
	})
	s.mux.HandleFunc("/v1/", func(w http.ResponseWriter, r *http.Request) { s.fail(w, missing) })
}

// file serves the original by content hash: the phone's cache uses the same name.
func (s *Server) file(w http.ResponseWriter, r *http.Request, _ *Device) (any, error) {
	sha := r.PathValue("sha")
	rows, err := s.db.Query("SELECT root, path, size, mtime FROM tracks WHERE sha256 = ? AND gone = 0", sha)
	if err != nil {
		return nil, err
	}
	type place struct {
		root, path  string
		size, mtime int64
	}
	var all []place
	for rows.Next() {
		var p place
		if err = rows.Scan(&p.root, &p.path, &p.size, &p.mtime); err != nil {
			rows.Close()
			return nil, err
		}
		all = append(all, p)
	}
	if err = rows.Err(); err != nil {
		return nil, err
	}
	for _, p := range all {
		root := s.root(p.root)
		if root == nil {
			continue
		}
		f, err := root.fs.Open(filepath.FromSlash(p.path))
		if err != nil {
			continue
		}
		st, err := f.Stat()
		if err != nil || !st.Mode().IsRegular() || st.Size() != p.size || st.ModTime().UnixNano() != p.mtime {
			// Changed since the scan: this is no longer the content that was asked for.
			f.Close()
			continue
		}
		defer f.Close()
		h := w.Header()
		h.Set("ETag", `"`+sha+`"`)
		h.Set("Cache-Control", "private, max-age=31536000, immutable")
		h.Set("Content-Security-Policy", "sandbox; default-src 'none'")
		if h.Get("Content-Type") == "" {
			h.Set("Content-Type", "application/octet-stream")
		}
		if r.URL.Query().Get("save") != "" {
			h.Set("Content-Disposition", mime.FormatMediaType("attachment", map[string]string{"filename": path.Base(p.path)}))
		}
		http.ServeContent(w, r, "", time.Time{}, f)
		return nil, nil
	}
	return nil, missing
}

const trackColumns = "id, root, path, size, sha256, title, artist, album_artist, album, composer, genre, comment, year, track_no, disc_no, lyrics <> '', format, rate, bits, channels, kbps, lossless, duration_ms, track_db, album_db, peak, cover, error, created"

func scanTrack(rows *sql.Rows, t *Track) error {
	return rows.Scan(&t.ID, &t.Root, &t.Path, &t.Size, &t.Sha256, &t.Title, &t.Artist, &t.AlbumArtist, &t.Album, &t.Composer, &t.Genre, &t.Comment, &t.Year, &t.TrackNo, &t.DiscNo, &t.HasLyrics, &t.Format, &t.Rate, &t.Bits, &t.Channels, &t.Kbps, &t.Lossless, &t.DurationMs, &t.TrackDb, &t.AlbumDb, &t.Peak, &t.Cover, &t.Error, &t.Created)
}

type Library struct {
	Rev       int64      `json:"rev"`
	Tracks    []Track    `json:"tracks"`
	Playlists []Playlist `json:"playlists"`
	Gone      []string   `json:"gone"` // tracks and playlists to forget
	Scan      *[2]int    `json:"scan"` // done, total
}

func (s *Server) library(since int64) (*Library, error) {
	tx, err := s.db.Begin()
	if err != nil {
		return nil, err
	}
	defer tx.Rollback()
	l := &Library{Tracks: []Track{}, Playlists: []Playlist{}, Gone: []string{}}
	if err = tx.QueryRow("SELECT COALESCE((SELECT CAST(v AS INTEGER) FROM meta WHERE k = 'rev'), 0)").Scan(&l.Rev); err != nil {
		return nil, err
	}
	// A restored database is older than the client: start over.
	if since > l.Rev {
		return nil, failure{410, "start over"}
	}
	rows, err := tx.Query("SELECT "+trackColumns+" FROM tracks WHERE gone = 0 AND rev > ?", since)
	if err != nil {
		return nil, err
	}
	for rows.Next() {
		var t Track
		if err = scanTrack(rows, &t); err != nil {
			rows.Close()
			return nil, err
		}
		l.Tracks = append(l.Tracks, t)
	}
	if err = rows.Err(); err != nil {
		return nil, err
	}
	rows, err = tx.Query("SELECT id, name, items, updated FROM playlists WHERE gone = 0 AND rev > ? ORDER BY name", since)
	if err != nil {
		return nil, err
	}
	for rows.Next() {
		var p Playlist
		var items string
		if err = rows.Scan(&p.ID, &p.Name, &items, &p.Updated); err == nil {
			err = json.Unmarshal([]byte(items), &p.Items)
		}
		if err != nil {
			rows.Close()
			return nil, err
		}
		l.Playlists = append(l.Playlists, p)
	}
	if err = rows.Err(); err != nil {
		return nil, err
	}
	if since > 0 {
		rows, err = tx.Query("SELECT id FROM tracks WHERE gone = 1 AND rev > ?1 UNION ALL SELECT id FROM playlists WHERE gone = 1 AND rev > ?1", since)
		if err != nil {
			return nil, err
		}
		for rows.Next() {
			var id string
			if err = rows.Scan(&id); err != nil {
				rows.Close()
				return nil, err
			}
			l.Gone = append(l.Gone, id)
		}
		if err = rows.Err(); err != nil {
			return nil, err
		}
	}
	if p := s.progress.Load(); p != nil {
		done, total := p.get()
		l.Scan = &[2]int{done, total}
	}
	return l, nil
}

var goodID = regexp.MustCompile(`^[\w-]{8,64}$`)

func (s *Server) savePlaylist(w http.ResponseWriter, r *http.Request, _ *Device) (any, error) {
	var b struct {
		Name  string
		Items []string
	}
	id := r.PathValue("id")
	if err := read(r, &b); err != nil {
		return nil, err
	}
	return s.putPlaylist(id, b.Name, b.Items)
}

func (s *Server) putPlaylist(id, name string, list []string) (*Playlist, error) {
	if !goodID.MatchString(id) || len(list) > 20000 {
		return nil, bad
	}
	p := &Playlist{ID: id, Name: cleanName(name), Items: list, Updated: s.now().UnixMilli()}
	if p.Items == nil {
		p.Items = []string{}
	}
	err := change(s.db, func(tx *sql.Tx, rev int64) error {
		find, err := tx.Prepare("SELECT EXISTS (SELECT 1 FROM tracks WHERE id = ?)")
		if err != nil {
			return err
		}
		defer find.Close()
		for _, x := range p.Items {
			var ok bool
			if err := find.QueryRow(x).Scan(&ok); err != nil {
				return err
			} else if !ok {
				return failure{400, fmt.Sprintf("no track %q", x)}
			}
		}
		items, _ := json.Marshal(p.Items)
		_, err = tx.Exec("INSERT OR REPLACE INTO playlists VALUES (?, ?, ?, ?, 0, ?)", p.ID, p.Name, string(items), p.Updated, rev)
		return err
	})
	if err != nil {
		return nil, err
	}
	s.mirrorPlaylists()
	return p, nil
}

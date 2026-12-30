package server

import (
	"context"
	"database/sql"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"io/fs"
	"log"
	"net/http"
	"os"
	"path"
	"path/filepath"
	"slices"
	"strconv"
	"strings"
	"time"
)

// Uploads arrive in pieces of at most 8 MiB (tunnels limit a request) and may be continued after a break.
// A finished file is checked against its SHA-256 and put in Artist/Album/01 - Title.ext at once.

const (
	maxFile   = 20 << 30
	maxPiece  = 8 << 20
	trashDir  = ".trash"
	trashDays = 30
)

type Edit struct {
	Title       *string `json:"title,omitempty"`
	Artist      *string `json:"artist,omitempty"`
	AlbumArtist *string `json:"album_artist,omitempty"`
	Album       *string `json:"album,omitempty"`
	Composer    *string `json:"composer,omitempty"`
	Genre       *string `json:"genre,omitempty"`
	Comment     *string `json:"comment,omitempty"`
	Year        *int    `json:"year,omitempty"`
	TrackNo     *int    `json:"track_no,omitempty"`
	DiscNo      *int    `json:"disc_no,omitempty"`
	Cover       *string `json:"cover,omitempty"`
}

func (e *Edit) words() map[string]*string {
	return map[string]*string{"TITLE": e.Title, "ARTIST": e.Artist, "ALBUMARTIST": e.AlbumArtist, "ALBUM": e.Album, "COMPOSER": e.Composer, "GENRE": e.Genre, "COMMENT": e.Comment}
}
func (e *Edit) numbers() map[string]*int {
	return map[string]*int{"DATE": e.Year, "TRACKNUMBER": e.TrackNo, "DISCNUMBER": e.DiscNo}
}
func (e *Edit) apply(t *Track) {
	for from, to := range map[*string]*string{e.Title: &t.Title, e.Artist: &t.Artist, e.AlbumArtist: &t.AlbumArtist, e.Album: &t.Album, e.Composer: &t.Composer, e.Genre: &t.Genre, e.Comment: &t.Comment, e.Cover: &t.Cover} {
		if from != nil {
			*to = *from
		}
	}
	for from, to := range map[*int]*int{e.Year: &t.Year, e.TrackNo: &t.TrackNo, e.DiscNo: &t.DiscNo} {
		if from != nil {
			*to = *from
		}
	}
}
func applyEdit(tx *sql.Tx, t *Track) error {
	var raw string
	if err := tx.QueryRow("SELECT json FROM edits WHERE id = ?", t.ID).Scan(&raw); err == sql.ErrNoRows {
		return nil
	} else if err != nil {
		return err
	}
	var e Edit
	if err := json.Unmarshal([]byte(raw), &e); err != nil {
		return err
	}
	e.apply(t)
	return nil
}

func (s *Server) track(id string) (*Track, error) {
	rows, err := s.db.Query("SELECT "+trackColumns+" FROM tracks WHERE id = ? AND gone = 0", id)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	if !rows.Next() {
		return nil, missing
	}
	t := &Track{}
	return t, scanTrack(rows, t)
}

// home is where a track belongs: Artist/Album/01 - Title.ext, "1-01" when there are several discs.
func home(t *Track) string {
	ext := strings.ToLower(path.Ext(t.Path))
	artist := t.AlbumArtist
	if artist == "" {
		artist = t.Artist
	}
	if artist == "" {
		artist = "Unknown Artist"
	}
	name := safeName(t.Title)
	if t.TrackNo > 0 {
		n := fmt.Sprintf("%02d", t.TrackNo)
		if t.DiscNo > 1 || (t.DiscNo == 1 && strings.Contains(strings.ToLower(t.Path), "disc")) {
			n = fmt.Sprintf("%d-%s", t.DiscNo, n)
		}
		name = n + " - " + name
	}
	dir := safeName(artist)
	if t.Album != "" {
		dir += "/" + safeName(t.Album)
	}
	return dir + "/" + name + ext
}

// free returns p, or "p (2)" and so on when the place is taken.
func (r *Root) free(p string) string {
	ext := path.Ext(p)
	for i := 2; ; i++ {
		if _, err := r.fs.Lstat(filepath.FromSlash(p)); err != nil {
			return p
		}
		p = strings.TrimSuffix(strings.TrimSuffix(p, ext), fmt.Sprintf(" (%d)", i-1)) + fmt.Sprintf(" (%d)", i) + ext
	}
}

// take moves an outside file into the library.
func (r *Root) take(from, p string) error {
	to := filepath.FromSlash(p)
	if err := r.fs.MkdirAll(filepath.Dir(to), 0o755); err != nil {
		return err
	}
	if os.Rename(from, filepath.Join(r.Dir, to)) == nil {
		return nil
	}
	// The data and the music may be on different disks.
	in, err := os.Open(from)
	if err != nil {
		return err
	}
	defer in.Close()
	part := filepath.Join(filepath.Dir(to), ".part-"+token(6))
	out, err := r.fs.OpenFile(part, os.O_CREATE|os.O_EXCL|os.O_WRONLY, 0o644)
	if err != nil {
		return err
	}
	_, err = io.Copy(out, in)
	if e := out.Sync(); err == nil {
		err = e
	}
	if e := out.Close(); err == nil {
		err = e
	}
	if err == nil {
		err = r.fs.Rename(part, to)
	}
	if err != nil {
		r.fs.Remove(part)
		return err
	}
	return os.Remove(from)
}

// known finds a track by its content now or before its tags were changed.
func (s *Server) known(sha string, id *string) error {
	return s.db.QueryRow("SELECT id FROM tracks WHERE gone = 0 AND (sha256 = ?1 OR id = (SELECT id FROM was WHERE sha256 = ?1)) LIMIT 1", sha).Scan(id)
}

func (s *Server) onDisk(t *Track) bool {
	root := s.root(t.Root)
	if root == nil {
		return false
	}
	i, err := os.Stat(filepath.Join(root.Dir, filepath.FromSlash(t.Path)))
	return err == nil && i.Size() == t.Size
}

func (s *Server) editRoutes() {
	s.on("POST /v1/uploads/check", Add, func(w http.ResponseWriter, r *http.Request, _ *Device) (any, error) {
		var b struct{ Sha256 []string }
		if err := read(r, &b); err != nil {
			return nil, err
		}
		out := map[string]string{}
		for _, x := range b.Sha256 {
			var id string
			if err := s.known(x, &id); err == nil {
				// A phone may delete its copy because of this answer: the file must really be there.
				if t, err := s.track(id); err == nil && s.onDisk(t) {
					out[x] = id
				}
			} else if err != sql.ErrNoRows {
				return nil, err
			}
		}
		return out, nil
	})
	s.on("GET /v1/uploads/{sha}", Add, func(w http.ResponseWriter, r *http.Request, _ *Device) (any, error) {
		p, err := s.part(r)
		if err != nil {
			return nil, err
		}
		i, err := os.Stat(p)
		if err != nil {
			return map[string]int64{"got": 0}, nil
		}
		return map[string]int64{"got": i.Size()}, nil
	})
	s.on("PUT /v1/uploads/{sha}", Add, s.piece)
	s.on("POST /v1/uploads/{sha}", Add, s.finish)
	s.on("DELETE /v1/uploads/{sha}", Add, func(w http.ResponseWriter, r *http.Request, _ *Device) (any, error) {
		p, err := s.part(r)
		if err != nil {
			return nil, err
		}
		os.Remove(p)
		return map[string]any{}, nil
	})
	s.on("POST /v1/covers", Add, func(w http.ResponseWriter, r *http.Request, _ *Device) (any, error) {
		b, err := io.ReadAll(http.MaxBytesReader(w, r.Body, maxPiece))
		if err != nil {
			return nil, failure{413, "too large"}
		}
		n := s.saveCover(b)
		if n == "" {
			return nil, failure{415, "not a picture"}
		}
		return map[string]string{"cover": n}, nil
	})
	s.on("PATCH /v1/tracks", Add, s.edit)
	s.on("POST /v1/tracks/trash", Add, s.trash)
	s.on("POST /v1/tracks/restore", Add, s.restore)
	s.on("GET /v1/tracks/{id}/images", Listen, func(w http.ResponseWriter, r *http.Request, _ *Device) (any, error) {
		t, err := s.track(r.PathValue("id"))
		if err != nil {
			return nil, err
		}
		return s.images(t), nil
	})
	s.on("GET /v1/tracks/{id}/images/{name...}", Listen, func(w http.ResponseWriter, r *http.Request, _ *Device) (any, error) {
		t, err := s.track(r.PathValue("id"))
		if err != nil {
			return nil, err
		}
		n := r.PathValue("name")
		if !slices.Contains(s.images(t), n) {
			return nil, missing
		}
		f, err := s.root(t.Root).fs.Open(filepath.FromSlash(path.Join(path.Dir(t.Path), n)))
		if err != nil {
			return nil, missing
		}
		defer f.Close()
		head := make([]byte, 512)
		k, _ := io.ReadFull(f, head)
		kind := http.DetectContentType(head[:k])
		if !images[kind] {
			return nil, missing
		}
		f.Seek(0, io.SeekStart)
		w.Header().Set("Content-Type", kind)
		w.Header().Set("Cache-Control", "private, max-age=3600")
		http.ServeContent(w, r, "", time.Time{}, f)
		return nil, nil
	})
	s.on("POST /v1/tracks/{id}/images", Add, func(w http.ResponseWriter, r *http.Request, _ *Device) (any, error) {
		t, err := s.track(r.PathValue("id"))
		if err != nil {
			return nil, err
		}
		if t.Root != "music" {
			return nil, failure{409, "read-only collection"}
		}
		b, err := io.ReadAll(http.MaxBytesReader(w, r.Body, maxPiece))
		if err != nil {
			return nil, failure{413, "too large"}
		}
		ext := map[string]string{"image/jpeg": ".jpg", "image/png": ".png", "image/webp": ".webp"}[http.DetectContentType(b)]
		if ext == "" {
			return nil, failure{415, "not a picture"}
		}
		n := r.URL.Query().Get("name")
		n = safeName(strings.TrimSuffix(path.Base("/"+n), path.Ext(n))) + ext
		s.filesMu.Lock()
		defer s.filesMu.Unlock()
		m := s.roots[0]
		p := m.free(path.Join(path.Dir(t.Path), n))
		return map[string]string{"name": path.Base(p)}, m.fs.WriteFile(filepath.FromSlash(p), b, 0o644)
	})
}

// images lists a booklet: pictures beside the track and one folder deeper (Scans, Artwork…).
func (s *Server) images(t *Track) []string {
	out := []string{}
	r := s.root(t.Root)
	if r == nil || path.Dir(t.Path) == "." {
		return out
	}
	dir := path.Dir(t.Path)
	is := func(n string) bool {
		return !strings.HasPrefix(n, ".") && slices.Contains([]string{".jpg", ".jpeg", ".png", ".webp"}, strings.ToLower(path.Ext(n)))
	}
	list, _ := fs.ReadDir(r.fs.FS(), dir)
	for _, e := range list {
		if !e.IsDir() && is(e.Name()) {
			out = append(out, e.Name())
		} else if e.IsDir() && slices.Contains([]string{"scans", "scan", "artwork", "booklet", "covers", "art"}, strings.ToLower(e.Name())) {
			more, _ := fs.ReadDir(r.fs.FS(), path.Join(dir, e.Name()))
			for _, x := range more {
				if !x.IsDir() && is(x.Name()) {
					out = append(out, e.Name()+"/"+x.Name())
				}
			}
		}
	}
	return out[:min(len(out), 200)]
}

func (s *Server) part(r *http.Request) (string, error) {
	sha := r.PathValue("sha")
	if !hexName.MatchString(sha) {
		return "", bad
	}
	return filepath.Join(s.uploads, sha+".part"), nil
}

func (s *Server) piece(w http.ResponseWriter, r *http.Request, _ *Device) (any, error) {
	p, err := s.part(r)
	if err != nil {
		return nil, err
	}
	at, err := strconv.ParseInt(r.URL.Query().Get("at"), 10, 64)
	if err != nil || at < 0 || at > maxFile {
		return nil, bad
	}
	b, err := io.ReadAll(http.MaxBytesReader(w, r.Body, maxPiece))
	if err != nil {
		return nil, failure{413, "too large"}
	}
	f, err := os.OpenFile(p, os.O_CREATE|os.O_WRONLY, 0o600)
	if err != nil {
		return nil, err
	}
	defer f.Close()
	i, err := f.Stat()
	if err != nil {
		return nil, err
	}
	if at > i.Size() {
		return nil, failure{409, "a piece is missing"}
	}
	if _, err = f.WriteAt(b, at); err != nil {
		os.Remove(p) // the disk is full: give the space back
		return nil, failure{507, "no space left"}
	}
	return map[string]int64{"got": max(i.Size(), at+int64(len(b)))}, nil
}

func (s *Server) finish(w http.ResponseWriter, r *http.Request, _ *Device) (any, error) {
	p, err := s.part(r)
	if err != nil {
		return nil, err
	}
	var b struct{ Name string } // "Folder/Album/file.flac" as it was on the computer
	if err = read(r, &b); err != nil {
		return nil, err
	}
	name := path.Base(path.Clean("/" + strings.ReplaceAll(b.Name, "\\", "/")))
	if !isAudio(name) {
		return nil, failure{415, "not audio"}
	}
	sha := r.PathValue("sha")
	s.filesMu.Lock()
	defer s.filesMu.Unlock()
	var id string
	if err = s.known(sha, &id); err == nil {
		os.Remove(p)
		t, err := s.track(id)
		return map[string]any{"track": t, "had": true}, err
	} else if err != sql.ErrNoRows {
		return nil, err
	}
	f, err := os.Open(p)
	if err != nil {
		return nil, missing
	}
	got, err := digest(f)
	f.Close()
	if err != nil {
		return nil, err
	}
	if got != sha {
		os.Remove(p)
		return nil, failure{422, "damaged on the way"}
	}
	// Its folder on the computer names the artist and album when the tags do not.
	dirs := strings.Split(strings.Trim(path.Dir(path.Clean("/"+strings.ReplaceAll(b.Name, "\\", "/"))), "/"), "/")
	for i := range dirs {
		dirs[i] = safeName(dirs[i])
	}
	if len(dirs) > 2 {
		dirs = dirs[len(dirs)-2:]
	}
	m := s.roots[0]
	first := m.free(path.Join(".incoming", token(6), path.Join(dirs...), safeName(strings.TrimSuffix(name, path.Ext(name)))+strings.ToLower(path.Ext(name))))
	if err = m.take(p, first); err != nil {
		return nil, err
	}
	defer m.fs.RemoveAll(filepath.FromSlash(strings.Join(strings.SplitN(first, "/", 3)[:2], "/")))
	t, err := s.readFile(r.Context(), m, first)
	if err != nil {
		return nil, err
	}
	if t == nil || t.Error {
		return nil, failure{415, "not audio"}
	}
	to := m.free(home(t))
	if err = m.fs.MkdirAll(filepath.FromSlash(path.Dir(to)), 0o755); err != nil {
		return nil, err
	}
	if err = m.fs.Rename(filepath.FromSlash(first), filepath.FromSlash(to)); err != nil {
		return nil, err
	}
	t.Path = to
	if err = s.put(m, t); err != nil {
		return nil, err
	}
	return map[string]any{"track": t, "had": false}, nil
}

func (s *Server) edit(w http.ResponseWriter, r *http.Request, _ *Device) (any, error) {
	var b struct {
		IDs    []string `json:"ids"`
		Fields Edit     `json:"fields"`
	}
	if err := read(r, &b); err != nil {
		return nil, err
	}
	e := &b.Fields
	if len(b.IDs) == 0 || len(b.IDs) > 5000 || (e.Title != nil && strings.TrimSpace(*e.Title) == "") {
		return nil, bad
	}
	for _, v := range e.words() {
		if v != nil && len(*v) > 20000 {
			return nil, bad
		}
	}
	for _, v := range e.numbers() {
		if v != nil && (*v < 0 || *v > 9999) {
			return nil, bad
		}
	}
	var cover *[]byte
	if e.Cover != nil {
		c := []byte{}
		if *e.Cover != "" {
			if !hexName.MatchString(*e.Cover) {
				return nil, bad
			}
			var err error
			if c, err = os.ReadFile(filepath.Join(s.covers, *e.Cover)); err != nil {
				return nil, bad
			}
		}
		cover = &c
	}
	tags := map[string]string{}
	for k, v := range e.words() {
		if v != nil {
			tags[k] = strings.TrimSpace(*v)
		}
	}
	for k, v := range e.numbers() {
		if v != nil {
			tags[k] = ""
			if *v > 0 {
				tags[k] = strconv.Itoa(*v)
			}
		}
	}
	s.filesMu.Lock()
	defer s.filesMu.Unlock()
	kept := 0                 // edits that live in our database only
	defer s.mirrorPlaylists() // they name files
	for _, id := range b.IDs {
		t, err := s.track(id)
		if err == error(missing) {
			continue
		} else if err != nil {
			return nil, err
		}
		if t.Root == "music" {
			if err = s.rewrite(r.Context(), t, tags, cover); err == nil {
				if err = s.follow(t); err != nil {
					return nil, err
				}
				continue
			}
			log.Printf("%s: tags stay in the database: %v", t.Path, err)
		}
		if err = s.keepEdit(t.ID, e); err != nil {
			return nil, err
		}
		kept++
	}
	return map[string]int{"kept": kept}, nil
}

// rewrite changes tags in a copy and swaps it in: a power cut leaves either the old or the new file.
func (s *Server) rewrite(ctx context.Context, t *Track, tags map[string]string, cover *[]byte) error {
	m := s.roots[0]
	dir := filepath.Join(filepath.Dir(filepath.FromSlash(t.Path)), ".edit-"+token(6))
	if err := m.fs.Mkdir(dir, 0o755); err != nil {
		return err
	}
	defer m.fs.RemoveAll(dir)
	tmp := filepath.Join(dir, "file"+strings.ToLower(path.Ext(t.Path)))
	in, err := m.fs.Open(filepath.FromSlash(t.Path))
	if err != nil {
		return err
	}
	defer in.Close()
	out, err := m.fs.OpenFile(tmp, os.O_CREATE|os.O_EXCL|os.O_WRONLY, 0o644)
	if err != nil {
		return err
	}
	_, err = io.Copy(out, in)
	if e := out.Close(); err == nil {
		err = e
	}
	if err != nil {
		return err
	}
	full := filepath.Join(m.Dir, tmp)
	if err = s.codecs.WriteTags(ctx, full, tags, cover); err != nil {
		return err
	}
	// Never swap in something that no longer plays the same.
	i, err := s.codecs.Probe(ctx, full)
	if err != nil {
		return err
	}
	if d := i.DurationMs - t.DurationMs; i.Format != t.Format || d > 100 || d < -100 {
		return errors.New("the file changed too much")
	}
	if err = m.fs.Rename(tmp, filepath.FromSlash(t.Path)); err != nil {
		return err
	}
	return s.index(ctx, m, t.Path)
}

// follow moves a file after its new tags, but only one that lay where its old tags put it: a person's own order is left alone.
// Pictures go along with the last track.
func (s *Server) follow(was *Track) error {
	t, err := s.track(was.ID)
	if err != nil {
		return err
	}
	to := home(t)
	if to == t.Path || !strings.EqualFold(t.Path, home(was)) {
		return nil
	}
	m := s.roots[0]
	from := t.Path
	if !strings.EqualFold(from, to) {
		to = m.free(to)
	}
	if err = m.fs.MkdirAll(filepath.FromSlash(path.Dir(to)), 0o755); err != nil {
		return err
	}
	if err = m.fs.Rename(filepath.FromSlash(from), filepath.FromSlash(to)); err != nil {
		return err
	}
	if err = change(s.db, func(tx *sql.Tx, rev int64) error {
		if _, err := tx.Exec("DELETE FROM tracks WHERE root = 'music' AND path = ? AND gone = 1", to); err != nil {
			return err
		}
		_, err := tx.Exec("UPDATE tracks SET path = ?, rev = ? WHERE id = ?", to, rev, t.ID)
		return err
	}); err != nil {
		return err
	}
	old, dir := path.Dir(from), path.Dir(to)
	if old == dir || old == "." || strings.HasPrefix(dir+"/", old+"/") {
		return nil
	}
	left, music := []string{}, false
	fs.WalkDir(m.fs.FS(), old, func(p string, d fs.DirEntry, err error) error {
		music = music || err != nil || (!d.IsDir() && isAudio(p))
		return err
	})
	if music {
		return nil
	}
	list, _ := fs.ReadDir(m.fs.FS(), old)
	for _, e := range list {
		left = append(left, e.Name())
	}
	for _, n := range left {
		if err = m.fs.Rename(filepath.FromSlash(old+"/"+n), filepath.FromSlash(m.free(dir+"/"+n))); err != nil {
			return err
		}
	}
	// Only empty folders go.
	for ; old != "."; old = path.Dir(old) {
		if m.fs.Remove(filepath.FromSlash(old)) != nil {
			break
		}
	}
	return nil
}

func (s *Server) keepEdit(id string, e *Edit) error {
	return change(s.db, func(tx *sql.Tx, rev int64) error {
		var old Edit
		var raw string
		if err := tx.QueryRow("SELECT json FROM edits WHERE id = ?", id).Scan(&raw); err == nil {
			json.Unmarshal([]byte(raw), &old)
		} else if err != sql.ErrNoRows {
			return err
		}
		add, _ := json.Marshal(e)
		if err := json.Unmarshal(add, &old); err != nil {
			return err
		}
		all, _ := json.Marshal(old)
		if _, err := tx.Exec("INSERT OR REPLACE INTO edits VALUES (?, ?)", id, string(all)); err != nil {
			return err
		}
		t := Track{}
		if err := tx.QueryRow("SELECT title, artist, album_artist, album, composer, genre, comment, year, track_no, disc_no, cover FROM tracks WHERE id = ?", id).Scan(&t.Title, &t.Artist, &t.AlbumArtist, &t.Album, &t.Composer, &t.Genre, &t.Comment, &t.Year, &t.TrackNo, &t.DiscNo, &t.Cover); err != nil {
			return err
		}
		e.apply(&t)
		_, err := tx.Exec("UPDATE tracks SET title=?, artist=?, album_artist=?, album=?, composer=?, genre=?, comment=?, year=?, track_no=?, disc_no=?, cover=?, rev=? WHERE id = ?", t.Title, t.Artist, t.AlbumArtist, t.Album, t.Composer, t.Genre, t.Comment, t.Year, t.TrackNo, t.DiscNo, t.Cover, rev, id)
		return err
	})
}

func ids(r *http.Request) ([]string, error) {
	var b struct {
		IDs []string `json:"ids"`
	}
	if err := read(r, &b); err != nil {
		return nil, err
	}
	if len(b.IDs) == 0 || len(b.IDs) > 20000 {
		return nil, bad
	}
	return b.IDs, nil
}

// trash moves files to .trash for 30 days; nothing is deleted at once, and a read-only collection not at all.
func (s *Server) trash(w http.ResponseWriter, r *http.Request, _ *Device) (any, error) {
	list, err := ids(r)
	if err != nil {
		return nil, err
	}
	s.filesMu.Lock()
	defer s.filesMu.Unlock()
	m := s.roots[0]
	done, refused := []string{}, 0
	for _, id := range list {
		t, err := s.track(id)
		if err == error(missing) {
			continue
		} else if err != nil {
			return nil, err
		}
		if t.Root != "music" {
			refused++
			continue
		}
		if err = m.fs.MkdirAll(filepath.Join(trashDir, id), 0o755); err != nil {
			return nil, err
		}
		if err = m.fs.Rename(filepath.FromSlash(t.Path), filepath.Join(trashDir, id, "file")); err != nil {
			return nil, err
		}
		if err = change(s.db, func(tx *sql.Tx, rev int64) error {
			if _, err := tx.Exec("INSERT OR REPLACE INTO trash VALUES (?, ?, ?)", id, t.Path, s.now().Unix()); err != nil {
				return err
			}
			// Its old place is free for another file.
			_, err := tx.Exec("UPDATE tracks SET gone = 1, path = ?, rev = ? WHERE id = ?", trashDir+"/"+id+"/file", rev, id)
			return err
		}); err != nil {
			return nil, err
		}
		done = append(done, id)
	}
	return map[string]any{"ids": done, "refused": refused}, nil
}

func (s *Server) restore(w http.ResponseWriter, r *http.Request, _ *Device) (any, error) {
	list, err := ids(r)
	if err != nil {
		return nil, err
	}
	s.filesMu.Lock()
	defer s.filesMu.Unlock()
	m := s.roots[0]
	n := 0
	for _, id := range list {
		var p string
		if err := s.db.QueryRow("SELECT path FROM trash WHERE id = ?", id).Scan(&p); err == sql.ErrNoRows {
			continue
		} else if err != nil {
			return nil, err
		}
		to := m.free(p)
		if err = m.fs.MkdirAll(filepath.FromSlash(path.Dir(to)), 0o755); err != nil {
			return nil, err
		}
		if err = m.fs.Rename(filepath.Join(trashDir, id, "file"), filepath.FromSlash(to)); err != nil {
			return nil, err
		}
		m.fs.RemoveAll(filepath.Join(trashDir, id))
		if err = change(s.db, func(tx *sql.Tx, rev int64) error {
			if _, err := tx.Exec("DELETE FROM trash WHERE id = ?", id); err != nil {
				return err
			}
			// A track that was here and is gone must not hold the place.
			if _, err := tx.Exec("DELETE FROM tracks WHERE root = 'music' AND path = ? AND gone = 1", to); err != nil {
				return err
			}
			_, err := tx.Exec("UPDATE tracks SET gone = 0, path = ?, rev = ? WHERE id = ?", to, rev, id)
			return err
		}); err != nil {
			return nil, err
		}
		n++
	}
	return map[string]int{"restored": n}, nil
}

// tidy empties old trash and forgotten uploads.
func (s *Server) tidy() {
	s.filesMu.Lock()
	defer s.filesMu.Unlock()
	rows, err := s.db.Query("SELECT id FROM trash WHERE at < ?", s.now().AddDate(0, 0, -trashDays).Unix())
	if err != nil {
		return
	}
	var old []string
	for rows.Next() {
		var id string
		if rows.Scan(&id) == nil {
			old = append(old, id)
		}
	}
	rows.Close()
	for _, id := range old {
		if s.roots[0].fs.RemoveAll(filepath.Join(trashDir, id)) == nil {
			s.db.Exec("DELETE FROM trash WHERE id = ?", id)
		}
	}
	s.db.Exec("DELETE FROM state WHERE at < ?", s.now().AddDate(0, 0, -stateDays).Unix())
	s.backup()
	list, _ := os.ReadDir(s.uploads)
	for _, e := range list {
		if i, err := e.Info(); err == nil && s.now().Sub(i.ModTime()) > 7*24*time.Hour {
			os.Remove(filepath.Join(s.uploads, e.Name()))
		}
	}
}

package server

import (
	"context"
	"crypto/sha256"
	"database/sql"
	"encoding/hex"
	"io"
	"io/fs"
	"log"
	"math"
	"net/http"
	"os"
	"path"
	"path/filepath"
	"regexp"
	"runtime"
	"strconv"
	"strings"
	"sync"
	"time"
)

// Library folders. The first is ours to write to; the others are only read.
type Root struct {
	Name string // stable: part of the database key
	Dir  string
	fs   *os.Root
}

var audio = func() map[string]bool {
	m := map[string]bool{}
	for _, x := range strings.Fields("flac wav wave w64 rf64 bwf aif aiff aifc au snd caf mp3 mp2 mp1 mpga aac m4a m4b mp4 alac ogg oga opus mka webm wv ape tta mpc mp+ mpp dsf dff ac3 eac3 ec3 mod xm it s3m mptm stm mtm med okt 669 far ult nsf nsfe gbs spc vgm vgz ay sap hes kss gym mid midi kar rmi") {
		m["."+x] = true
	}
	return m
}()

// .iso is audio only when it is an SACD image, so the codecs decide.
func isAudio(name string) bool {
	x := strings.ToLower(path.Ext(name))
	return audio[x] || x == ".iso"
}

type stamp struct{ size, mtime int64 }

// Scan brings the database in line with the folders. Only new and changed files are read.
func (s *Server) Scan(ctx context.Context) error {
	s.scanMu.Lock()
	defer s.scanMu.Unlock()
	names := []any{}
	for _, r := range s.roots {
		if err := s.scanRoot(ctx, r); err != nil {
			return err
		}
		names = append(names, r.Name)
	}
	// Collections that are no longer connected.
	where := " FROM tracks WHERE gone = 0 AND root NOT IN (?" + strings.Repeat(", ?", len(names)-1) + ")"
	var left bool
	if err := s.db.QueryRow("SELECT EXISTS (SELECT 1"+where+")", names...).Scan(&left); err != nil || !left {
		return err
	}
	return change(s.db, func(tx *sql.Tx, rev int64) error {
		_, err := tx.Exec("UPDATE tracks SET gone = 1, rev = ? WHERE id IN (SELECT id"+where+")", append([]any{rev}, names...)...)
		return err
	})
}

func (s *Server) scanRoot(ctx context.Context, r *Root) error {
	known := map[string]stamp{}
	rows, err := s.db.Query("SELECT path, size, mtime FROM tracks WHERE root = ? AND gone = 0", r.Name)
	if err != nil {
		return err
	}
	for rows.Next() {
		var p string
		var x stamp
		if err = rows.Scan(&p, &x.size, &x.mtime); err != nil {
			rows.Close()
			return err
		}
		known[p] = x
	}
	if err = rows.Err(); err != nil {
		return err
	}

	seen := map[string]bool{}
	var changed []string
	broken := false
	err = fs.WalkDir(r.fs.FS(), ".", func(p string, e fs.DirEntry, err error) error {
		if ctx.Err() != nil {
			return ctx.Err()
		}
		if err != nil {
			// An unreadable folder must not look like a deleted one.
			broken = true
			log.Printf("library %s: %v", r.Name, err)
			if e != nil && e.IsDir() {
				return fs.SkipDir
			}
			return nil
		}
		if p != "." && (strings.HasPrefix(e.Name(), ".") || e.Name() == "@eaDir") {
			if e.IsDir() {
				return fs.SkipDir
			}
			return nil
		}
		if e.IsDir() || !e.Type().IsRegular() || !isAudio(p) {
			return nil
		}
		i, err := e.Info()
		if err != nil {
			return nil
		}
		seen[p] = true
		if known[p] != (stamp{i.Size(), i.ModTime().UnixNano()}) {
			changed = append(changed, p)
		}
		return nil
	})
	if err != nil {
		return err
	}
	// A disk that is not mounted shows an empty folder: keep what we know.
	if len(known) > 0 && len(seen) == 0 {
		log.Printf("library %s is empty, is the disk connected? Keeping its %d tracks", r.Name, len(known))
		return nil
	}

	s.progress.Store(&Progress{Total: len(changed)})
	defer s.progress.Store(nil)
	work := make(chan string)
	var wg sync.WaitGroup
	for range max(1, min(4, runtime.NumCPU()-1)) {
		wg.Go(func() {
			for p := range work {
				if err := s.index(ctx, r, p); err != nil && ctx.Err() == nil {
					log.Printf("%s: %v", p, err)
				}
				s.progress.Load().add()
			}
		})
	}
	for _, p := range changed {
		if ctx.Err() != nil {
			break
		}
		work <- p
	}
	close(work)
	wg.Wait()
	if ctx.Err() != nil || broken {
		return ctx.Err()
	}
	var lost []string
	for p := range known {
		if !seen[p] {
			lost = append(lost, p)
		}
	}
	if len(lost) == 0 {
		return nil
	}
	return change(s.db, func(tx *sql.Tx, rev int64) error {
		for _, p := range lost {
			if _, err := tx.Exec("UPDATE tracks SET gone = 1, rev = ? WHERE root = ? AND path = ?", rev, r.Name, p); err != nil {
				return err
			}
		}
		return nil
	})
}

func digest(f io.Reader) (string, error) {
	h := sha256.New()
	_, err := io.Copy(h, f)
	return hex.EncodeToString(h.Sum(nil)), err
}

var (
	year   = regexp.MustCompile(`\d{4}`)
	digits = regexp.MustCompile(`^-?\d+$`)
	number = regexp.MustCompile(`^\s*(\d+)`)
	named  = regexp.MustCompile(`^(\d{1,3})\s*[-–.\s]\s*(.+)$`)
)

func gain(s string) *float64 {
	s, _, _ = strings.Cut(strings.TrimSpace(strings.ReplaceAll(s, ",", ".")), " ")
	n, err := strconv.ParseFloat(strings.TrimSuffix(strings.ToLower(s), "db"), 64)
	if err != nil || !(math.Abs(n) < 60) {
		return nil
	}
	n = math.Round(n*100) / 100
	return &n
}

// r128: Opus counts from −23 LUFS in 1/256 dB, ReplayGain 2 from −18.
func r128(s string) *float64 {
	if !digits.MatchString(strings.TrimSpace(s)) {
		return nil
	}
	n, _ := strconv.ParseFloat(strings.TrimSpace(s), 64)
	n = math.Round((n/256+5)*100) / 100
	return &n
}
func first(s string) int {
	if m := number.FindStringSubmatch(s); m != nil {
		n, _ := strconv.Atoi(m[1])
		return min(9999, n)
	}
	return 0
}

// index reads one file. A moved or renamed file keeps its id, so playlists survive.
func (s *Server) index(ctx context.Context, r *Root, p string) error {
	t, err := s.readFile(ctx, r, p)
	if err != nil || t == nil {
		return err
	}
	return s.put(r, t)
}

// readFile returns nil when the file is not ours to take: still being copied, or a disk image without music.
func (s *Server) readFile(ctx context.Context, r *Root, p string) (*Track, error) {
	f, err := r.fs.Open(filepath.FromSlash(p))
	if err != nil {
		return nil, err
	}
	defer f.Close()
	st, err := f.Stat()
	if err != nil {
		return nil, err
	}
	sha, err := digest(f)
	if err != nil {
		return nil, err
	}
	// Still being copied: the next scan will take it.
	if again, err := f.Stat(); err != nil || again.Size() != st.Size() || !again.ModTime().Equal(st.ModTime()) {
		return nil, err
	}
	full := filepath.Join(r.Dir, filepath.FromSlash(p))
	info, broken := s.codecs.Probe(ctx, full)
	if broken != nil && strings.EqualFold(path.Ext(p), ".iso") {
		return nil, nil
	}
	raw, _ := s.codecs.Tags(ctx, full)
	tags := map[string]string{}
	if m, ok := raw["tags"].(map[string]any); ok {
		for k, v := range m {
			if t, ok := v.(string); ok {
				tags[k] = t
			}
		}
	}
	line := func(k string) string { return strings.Join(strings.Fields(tags[k]), " ") }
	or := func(k ...string) string {
		for _, x := range k {
			if t := strings.TrimSpace(tags[x]); t != "" {
				return t
			}
		}
		return ""
	}
	t := Track{
		Root: r.Name, Path: p, Size: st.Size(), mtime: st.ModTime().UnixNano(), Sha256: sha,
		Title: line("title"), Artist: line("artist"), AlbumArtist: line("albumartist"), Album: line("album"), Composer: line("composer"), Genre: line("genre"), Comment: or("comment"),
		TrackNo: first(tags["tracknumber"]), DiscNo: first(tags["discnumber"]), Lyrics: or("lyrics", "unsyncedlyrics", "syncedlyrics"),
		Format: info.Format, Rate: info.Rate, Bits: info.Bits, Channels: info.Channels, Kbps: info.Kbps, Lossless: info.Lossless, DurationMs: info.DurationMs,
		TrackDb: gain(tags["replaygain_track_gain"]), AlbumDb: gain(tags["replaygain_album_gain"]), Error: broken != nil,
	}
	t.Year, _ = strconv.Atoi(year.FindString(or("date", "originaldate", "year")))
	if t.TrackDb == nil {
		t.TrackDb = r128(tags["r128_track_gain"])
	}
	if t.AlbumDb == nil {
		t.AlbumDb = r128(tags["r128_album_gain"])
	}
	if v, err := strconv.ParseFloat(strings.TrimSpace(tags["replaygain_track_peak"]), 64); err == nil && v > 0 && v < 100 {
		t.Peak = v
	}
	if t.Title == "" {
		// "Artist/Album/01 - Name.flac" says enough on its own.
		t.Title = strings.TrimSuffix(path.Base(p), path.Ext(p))
		if m := named.FindStringSubmatch(t.Title); m != nil {
			t.Title = m[2]
			if t.TrackNo == 0 {
				t.TrackNo = first(m[1])
			}
		}
		if d := strings.Split(path.Dir(p), "/"); len(d) >= 2 && t.Artist == "" && t.Album == "" {
			t.Artist, t.Album = d[len(d)-2], d[len(d)-1]
		}
	}
	if c, _ := raw["cover"].(string); c != "" {
		t.Cover = s.embeddedCover(ctx, full)
	}
	if t.Cover == "" {
		t.Cover = s.folderCover(r, path.Dir(p))
	}
	return &t, nil
}

func (s *Server) put(r *Root, t *Track) error {
	return change(s.db, func(tx *sql.Tx, rev int64) error {
		now := s.now().UnixMilli()
		var old string
		err := tx.QueryRow("SELECT id, created, sha256 FROM tracks WHERE root = ? AND path = ?", r.Name, t.Path).Scan(&t.ID, &t.Created, &old)
		if err == sql.ErrNoRows {
			// The same content whose old place is empty now: it was moved.
			rows, err := tx.Query("SELECT id, root, path, created FROM tracks WHERE sha256 = ?", t.Sha256)
			if err != nil {
				return err
			}
			for rows.Next() && t.ID == "" {
				var id, root, p string
				var created int64
				if err = rows.Scan(&id, &root, &p, &created); err == nil && !s.exists(root, p) {
					t.ID, t.Created = id, created
				}
			}
			rows.Close()
			if t.ID == "" {
				t.ID, t.Created = token(12), now
			}
		} else if err != nil {
			return err
		}
		if old != "" && old != t.Sha256 {
			if _, err = tx.Exec("INSERT OR REPLACE INTO was VALUES (?, ?)", old, t.ID); err != nil {
				return err
			}
		}
		if err = applyEdit(tx, t); err != nil {
			return err
		}
		_, err = tx.Exec("INSERT OR REPLACE INTO tracks VALUES (?,?,?,?,?,?, ?,?,?,?,?,?,?, ?,?,?,?, ?,?,?,?,?,?,?, ?,?,?,?,?, ?,0,?)",
			t.ID, t.Root, t.Path, t.Size, t.mtime, t.Sha256,
			t.Title, t.Artist, t.AlbumArtist, t.Album, t.Composer, t.Genre, t.Comment,
			t.Year, t.TrackNo, t.DiscNo, t.Lyrics,
			t.Format, t.Rate, t.Bits, t.Channels, t.Kbps, t.Lossless, t.DurationMs,
			t.TrackDb, t.AlbumDb, t.Peak, t.Cover, t.Error, t.Created, rev)
		return err
	})
}
func (s *Server) root(name string) *Root {
	for _, r := range s.roots {
		if r.Name == name {
			return r
		}
	}
	return nil
}
func (s *Server) exists(root, p string) bool {
	r := s.root(root)
	if r == nil {
		return false
	}
	_, err := r.fs.Stat(filepath.FromSlash(p))
	return err == nil
}

// Covers are stored once per picture, named by content.
var images = map[string]bool{"image/jpeg": true, "image/png": true, "image/webp": true}

const maxCover = 20 << 20

func (s *Server) saveCover(b []byte) string {
	if len(b) == 0 || len(b) > maxCover || !images[http.DetectContentType(b)] {
		return ""
	}
	h := sha256.Sum256(b)
	name := hex.EncodeToString(h[:])
	to := filepath.Join(s.covers, name)
	if _, err := os.Stat(to); err == nil {
		return name
	}
	tmp, err := os.CreateTemp(s.covers, ".new-")
	if err != nil {
		return ""
	}
	_, err = tmp.Write(b)
	if e := tmp.Close(); err == nil {
		err = e
	}
	if err == nil {
		err = os.Rename(tmp.Name(), to)
	}
	if err != nil {
		os.Remove(tmp.Name())
		return ""
	}
	return name
}
func (s *Server) embeddedCover(ctx context.Context, file string) string {
	tmp := filepath.Join(s.covers, ".take-"+token(9))
	defer os.Remove(tmp)
	if ok, err := s.codecs.Cover(ctx, file, tmp); !ok || err != nil {
		return ""
	}
	if i, err := os.Stat(tmp); err != nil || i.Size() > maxCover {
		return ""
	}
	b, err := os.ReadFile(tmp)
	if err != nil {
		return ""
	}
	return s.saveCover(b)
}
func (s *Server) folderCover(r *Root, dir string) string {
	d, err := fs.ReadDir(r.fs.FS(), dir)
	if err != nil {
		return ""
	}
	best, at := "", 99
	for _, e := range d {
		n := strings.ToLower(e.Name())
		x := path.Ext(n)
		if e.IsDir() || (x != ".jpg" && x != ".jpeg" && x != ".png" && x != ".webp") {
			continue
		}
		for i, want := range []string{"cover", "folder", "front", "album"} {
			if i < at && strings.TrimSuffix(n, x) == want {
				best, at = e.Name(), i
			}
		}
	}
	if best == "" {
		return ""
	}
	f, err := r.fs.Open(filepath.Join(filepath.FromSlash(dir), best))
	if err != nil {
		return ""
	}
	defer f.Close()
	b, err := io.ReadAll(io.LimitReader(f, maxCover+1))
	if err != nil {
		return ""
	}
	return s.saveCover(b)
}

// Progress of the current scan.
type Progress struct {
	Total int `json:"total"`
	Done  int `json:"done"`
	mu    sync.Mutex
}

func (p *Progress) add() { p.mu.Lock(); p.Done++; p.mu.Unlock() }
func (p *Progress) get() (int, int) {
	p.mu.Lock()
	defer p.mu.Unlock()
	return p.Done, p.Total
}

// Watch rescans regularly. A poll works on every system and on network disks, where change events do not.
func (s *Server) Watch(ctx context.Context, every time.Duration) {
	for {
		if err := s.Scan(ctx); err != nil && ctx.Err() == nil {
			log.Printf("scan: %v", err)
		}
		s.tidy()
		select {
		case <-ctx.Done():
			return
		case <-s.rescan:
		case <-time.After(every):
		}
	}
}

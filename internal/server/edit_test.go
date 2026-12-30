package server

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

func shaOf(b []byte) string { h := sha256.Sum256(b); return hex.EncodeToString(h[:]) }

func (r *rig) raw(c *creds, method, target string, b []byte) *httptest.ResponseRecorder {
	q := httptest.NewRequest(method, target, bytes.NewReader(b))
	until := fmt.Sprint(r.clock.Add(time.Hour).Unix())
	signed := b
	if strings.HasPrefix(target, "/v1/uploads/") && method == "PUT" {
		signed = nil // the pieces are checked together, by the file's SHA-256
	}
	q.Header.Set("Authorization", "Ampwit "+c.id+":"+until+":"+sign(c.key, method, target, until, signed))
	w := httptest.NewRecorder()
	r.ServeHTTP(w, q)
	return w
}
func (r *rig) upload(c *creds, name string, b []byte) (t Track, had bool) {
	r.t.Helper()
	sha := shaOf(b)
	half := len(b) / 2
	for _, at := range []int{0, half} {
		end := half
		if at > 0 {
			end = len(b)
		}
		if w := r.raw(c, "PUT", fmt.Sprintf("/v1/uploads/%s?at=%d", sha, at), b[at:end]); w.Code != 200 {
			r.t.Fatal(w.Code, w.Body)
		}
	}
	var out struct {
		Track Track
		Had   bool
	}
	r.ok(c, "POST", "/v1/uploads/"+sha, map[string]string{"name": name}, &out)
	return out.Track, out.Had
}

func TestUpload(t *testing.T) {
	r := start(t)
	o := r.owner()
	a := wav(440, map[string]string{"INAM": "Song/1", "IART": "Artist", "IPRD": "Album", "ITRK": "2"})
	x, had := r.upload(o, "Downloads/whatever.WAV", a)
	if had || x.Path != "Artist/Album/02 - Song 1.wav" {
		t.Fatalf("place by tags: %+v", x)
	}
	if b, _ := os.ReadFile(filepath.Join(r.music, x.Path)); !bytes.Equal(a, b) {
		t.Fatal("content")
	}
	if y, had := r.upload(o, "again.wav", a); !had || y.ID != x.ID {
		t.Error("the same file twice", y)
	}
	y, _ := r.upload(o, "Band/Disc/03 Name.wav", wav(220, nil))
	if y.Path != "Band/Disc/03 - Name.wav" || y.Artist != "Band" || y.Album != "Disc" {
		t.Errorf("place by folders: %+v", y)
	}
	z, _ := r.upload(o, "../../../etc/passwd.wav", wav(230, nil))
	if strings.Contains(z.Path, "..") {
		t.Error(z.Path)
	}
	var have map[string]string
	r.ok(o, "POST", "/v1/uploads/check", map[string]any{"sha256": []string{x.Sha256, strings.Repeat("0", 64)}}, &have)
	if len(have) != 1 || have[x.Sha256] != x.ID {
		t.Error(have)
	}
	rev := r.library(o, 0).Rev
	r.scan()
	if l := r.library(o, rev); len(l.Tracks) != 0 {
		t.Errorf("a scan must agree with the upload: %+v", l.Tracks)
	}
	if l, _ := os.ReadDir(r.music + "/.incoming"); len(l) != 0 {
		t.Error("left behind", l)
	}

	// Damaged, foreign, out of order, too big, not allowed.
	sha := shaOf([]byte("a"))
	r.raw(o, "PUT", "/v1/uploads/"+sha+"?at=0", []byte("b"))
	r.code(422, o, "POST", "/v1/uploads/"+sha, map[string]string{"name": "a.mp3"})
	r.code(404, o, "POST", "/v1/uploads/"+sha, map[string]string{"name": "a.mp3"})
	r.raw(o, "PUT", "/v1/uploads/"+sha+"?at=0", []byte("a"))
	r.code(415, o, "POST", "/v1/uploads/"+sha, map[string]string{"name": "a.exe"})
	r.code(415, o, "POST", "/v1/uploads/"+sha, map[string]string{"name": "a.mp3"})
	if w := r.raw(o, "PUT", "/v1/uploads/"+shaOf([]byte("c"))+"?at=5", []byte("a")); w.Code != 409 {
		t.Error(w.Code)
	}
	r.code(400, o, "GET", "/v1/uploads/..%2f..%2fampwit.db", nil)
	k, _ := r.access.link(Listen, "", false)
	var g welcomed
	r.ok(nil, "POST", "/v1/claim", map[string]string{"link": k}, &g)
	if w := r.raw(g.creds(), "PUT", "/v1/uploads/"+sha+"?at=0", []byte("a")); w.Code != 403 {
		t.Error(w.Code)
	}
}

func TestEdit(t *testing.T) {
	r := start(t)
	o := r.owner()
	x, _ := r.upload(o, "A/B/01 One.wav", wav(440, nil))
	jpeg := append([]byte{0xFF, 0xD8, 0xFF, 0xE0}, bytes.Repeat([]byte{7}, 500)...)
	w := r.raw(o, "POST", "/v1/covers", jpeg)
	var c struct{ Cover string }
	json.Unmarshal(w.Body.Bytes(), &c)
	if w := r.raw(o, "POST", "/v1/covers", []byte("<svg onload=alert(1)>")); w.Code != 415 {
		t.Error(w.Code)
	}
	r.ok(o, "PUT", "/v1/playlists/playlist1", map[string]any{"name": "P", "items": []string{x.ID}}, nil)
	var out struct{ Kept int }
	r.ok(o, "PATCH", "/v1/tracks", map[string]any{"ids": []string{x.ID}, "fields": map[string]any{"title": "Назва", "artist": "Гурт", "year": 1999, "cover": c.Cover}}, &out)
	y, err := r.track(x.ID)
	if err != nil || out.Kept != 0 || y.Title != "Назва" || y.Artist != "Гурт" || y.Year != 1999 || y.Cover != c.Cover || y.Album != "B" && y.Album != "" || y.Sha256 == x.Sha256 {
		t.Fatalf("%v %d %+v", err, out.Kept, y)
	}
	// It is in the file itself.
	if g, _ := r.codecs.Tags(context.Background(), filepath.Join(r.music, y.Path)); fmt.Sprint(g["tags"]) == "" || !strings.Contains(fmt.Sprint(g), "Назва") || !strings.Contains(fmt.Sprint(g), "image/jpeg") {
		t.Error(g)
	}
	r.code(400, o, "PATCH", "/v1/tracks", map[string]any{"ids": []string{x.ID}, "fields": map[string]any{"title": " "}})
	r.code(400, o, "PATCH", "/v1/tracks", map[string]any{"ids": []string{x.ID}, "fields": map[string]any{"cover": "../../x"}})

	// A read-only collection: the file stays, the edit lives with us and survives a scan.
	src := wav(300, map[string]string{"INAM": "Old"})
	write(t, r.extra+"/e.wav", src)
	r.scan()
	var id string
	r.db.QueryRow("SELECT id FROM tracks WHERE path = 'e.wav'").Scan(&id)
	r.ok(o, "PATCH", "/v1/tracks", map[string]any{"ids": []string{id}, "fields": map[string]any{"title": "New"}}, &out)
	later := time.Now().Add(time.Hour)
	os.Chtimes(r.extra+"/e.wav", later, later)
	r.scan()
	if e, _ := r.track(id); out.Kept != 1 || e.Title != "New" {
		t.Error(out, e)
	}
	if b, _ := os.ReadFile(r.extra + "/e.wav"); !bytes.Equal(b, src) {
		t.Error("a read-only file was changed")
	}
	if l, _ := filepath.Glob(r.music + "/*/*/.edit-*"); len(l) != 0 {
		t.Error("left behind", l)
	}
}

func TestFollow(t *testing.T) {
	r := start(t)
	o := r.owner()
	tag := func(a, n string) map[string]string {
		return map[string]string{"IART": a, "IPRD": "Mix", "INAM": "S" + n, "ITRK": n}
	}
	a, _ := r.upload(o, "x/1.wav", wav(440, tag("Ann", "1")))
	b, _ := r.upload(o, "x/2.wav", wav(450, tag("Bob", "2")))
	write(t, r.music+"/Ann/Mix/Scans/p.png", []byte("\x89PNG\r\n\x1a\n"))
	write(t, r.music+"/Own order/z.wav", wav(460, tag("Cid", "3")))
	r.scan()
	var own string
	r.db.QueryRow("SELECT id FROM tracks WHERE path = 'Own order/z.wav'").Scan(&own)
	r.ok(o, "PATCH", "/v1/tracks", map[string]any{"ids": []string{a.ID, b.ID, own}, "fields": map[string]any{"album_artist": "Various Artists"}}, nil)
	for id, want := range map[string]string{a.ID: "Various Artists/Mix/01 - S1.wav", b.ID: "Various Artists/Mix/02 - S2.wav", own: "Own order/z.wav"} {
		if x, err := r.track(id); err != nil || x.Path != want || !r.exists("music", want) {
			t.Error(err, x, want)
		}
	}
	if !r.exists("music", "Various Artists/Mix/Scans/p.png") || r.exists("music", "Ann") || r.exists("music", "Bob") {
		t.Error("pictures and empty folders")
	}
	rev := r.library(o, 0).Rev
	r.scan()
	if l := r.library(o, rev); len(l.Tracks)+len(l.Gone) != 0 {
		t.Errorf("%+v", l)
	}
	// A swap of numbers never overwrites a neighbour.
	r.ok(o, "PATCH", "/v1/tracks", map[string]any{"ids": []string{a.ID, b.ID}, "fields": map[string]any{"track_no": 7, "title": "Same"}}, nil)
	x, _ := r.track(a.ID)
	y, _ := r.track(b.ID)
	if x.Path == y.Path || !r.exists("music", x.Path) || !r.exists("music", y.Path) {
		t.Error(x.Path, y.Path)
	}
}

func TestTrash(t *testing.T) {
	r := start(t)
	o := r.owner()
	b := wav(440, nil)
	x, _ := r.upload(o, "A/B/01 One.wav", b)
	write(t, r.extra+"/e.wav", wav(300, nil))
	r.scan()
	var other string
	r.db.QueryRow("SELECT id FROM tracks WHERE path = 'e.wav'").Scan(&other)
	var out struct {
		IDs     []string
		Refused int
	}
	r.ok(o, "POST", "/v1/tracks/trash", map[string]any{"ids": []string{x.ID, other}}, &out)
	if len(out.IDs) != 1 || out.Refused != 1 || r.exists("music", x.Path) || !r.exists("extra:"+mustReal(r.extra), "e.wav") {
		t.Fatal(out)
	}
	// Another file takes the place; the first comes back beside it.
	y, _ := r.upload(o, "A/B/01 One.wav", wav(441, nil))
	if y.ID == x.ID || y.Path != x.Path {
		t.Fatal("must be a new track", y)
	}
	r.scan()
	r.ok(o, "POST", "/v1/tracks/restore", map[string]any{"ids": []string{x.ID}}, nil)
	z, err := r.track(x.ID)
	if err != nil || z.Path != "A/B/01 - One (2).wav" {
		t.Fatal(err, z)
	}
	rev := r.library(o, 0).Rev
	r.scan()
	if l := r.library(o, rev); len(l.Tracks)+len(l.Gone) != 0 {
		t.Errorf("%+v", l)
	}
	r.ok(o, "POST", "/v1/tracks/trash", map[string]any{"ids": []string{x.ID}}, nil)
	r.clock = r.clock.AddDate(0, 0, trashDays+1)
	r.tidy()
	if r.exists("music", trashDir+"/"+x.ID) {
		t.Error("old trash stays")
	}
}
func mustReal(p string) string { a, _ := filepath.Abs(p); return a }

func TestPlayAndImages(t *testing.T) {
	r := start(t)
	o := r.owner()
	b := wav(440, nil)
	x, _ := r.upload(o, "A/B/01 One.wav", b)
	if w := r.do(o, "GET", "/v1/play/"+x.ID+"?can=wav", nil); w.Header().Get("Content-Type") != "audio/wav" || !bytes.Equal(w.Body.Bytes(), b) {
		t.Error("original", w.Code, w.Header())
	}
	w := r.do(o, "GET", "/v1/play/"+x.ID+"?can=mp3", nil, func(q *http.Request) { q.Header.Set("Range", "bytes=0-3") })
	if w.Code != 206 || w.Body.String() != "fLaC" {
		t.Error("converted", w.Code, w.Body)
	}
	jpeg := append([]byte{0xFF, 0xD8, 0xFF, 0xE0}, 1, 2, 3)
	if w := r.raw(o, "POST", "/v1/tracks/"+x.ID+"/images?name=..%2Fback.exe", jpeg); w.Code != 200 {
		t.Fatal(w.Body)
	}
	write(t, r.music+"/A/B/Scans/p1.png", []byte("\x89PNG\r\n\x1a\n"))
	write(t, r.music+"/A/B/fake.jpg", []byte("<html>"))
	var l []string
	r.ok(o, "GET", "/v1/tracks/"+x.ID+"/images", nil, &l)
	if fmt.Sprint(l) != "[Scans/p1.png back.jpg fake.jpg]" {
		t.Error(l)
	}
	r.code(200, o, "GET", "/v1/tracks/"+x.ID+"/images/Scans/p1.png", nil)
	r.code(404, o, "GET", "/v1/tracks/"+x.ID+"/images/fake.jpg", nil)
	r.code(404, o, "GET", "/v1/tracks/"+x.ID+"/images/01%20-%20One.wav", nil)
	var s struct{ Tracks, Free int64 }
	r.ok(o, "GET", "/v1/status", nil, &s)
	if s.Tracks != 1 || s.Free <= 0 {
		t.Error(s)
	}
}

func TestCompact(t *testing.T) {
	r := start(t)
	o := r.owner()
	x, _ := r.upload(o, "A/B/01 One.wav", wav(440, nil))
	var c struct {
		Ready  bool
		Sha256 string
		Size   int64
	}
	r.code(404, o, "GET", "/v1/compact/"+x.Sha256, nil)
	// Two phones ask at once and a short wait means "ask again".
	r.compactWait = 0
	for i := 0; !c.Ready; i++ {
		if i > 400 {
			t.Fatal("never ready")
		}
		r.ok(o, "POST", "/v1/compact/"+x.Sha256, nil, &c)
		time.Sleep(20 * time.Millisecond)
	}
	w := r.do(o, "GET", "/v1/compact/"+x.Sha256, nil)
	b := w.Body.Bytes()
	if w.Code != 200 || int64(len(b)) != c.Size || hashOf(string(b)) != c.Sha256 || string(b[:4]) != "OggS" || c.Size >= x.Size {
		t.Error(w.Code, len(b), c, x.Size)
	}
	// Made anew it is the same file, so a phone can go on where it stopped.
	r.compactWait = time.Minute
	os.Remove(r.compactName(x.Sha256))
	was := c.Sha256
	r.ok(o, "POST", "/v1/compact/"+x.Sha256, nil, &c)
	if c.Sha256 != was {
		t.Error("different bytes", c)
	}
	w = r.do(o, "GET", "/v1/compact/"+x.Sha256, nil, func(q *http.Request) { q.Header.Set("Range", "bytes=100-199") })
	if w.Code != 206 || !bytes.Equal(w.Body.Bytes(), b[100:200]) {
		t.Error("range", w.Code)
	}
	r.code(404, o, "POST", "/v1/compact/"+strings.Repeat("0", 64), nil)
	// The copy itself is small already.
	y, _ := r.upload(o, "A/B/02 Two.opus", b)
	r.code(415, o, "POST", "/v1/compact/"+y.Sha256, nil)
}

func TestPageAndLinks(t *testing.T) {
	r := start(t)
	o := r.owner()
	for p, kind := range map[string]string{"/": "text/html", "/app.js": "text/javascript", "/i18n/uk.json": "application/json"} {
		if w := r.do(nil, "GET", p, nil); w.Code != 200 || !strings.HasPrefix(w.Header().Get("Content-Type"), kind) {
			t.Error(p, w.Code, w.Header())
		}
	}
	r.code(404, nil, "GET", "/v1/nope", nil)
	var l struct {
		Key   string
		Links []struct {
			URL string
			QR  []byte
		}
	}
	w := r.do(o, "POST", "/v1/links", map[string]string{"role": "listen"}, func(q *http.Request) { q.Host = "192.168.1.5:8484" })
	json.Unmarshal(w.Body.Bytes(), &l)
	if len(l.Links) == 0 || !strings.HasSuffix(l.Links[0].URL, "/#"+l.Key) || !bytes.HasPrefix(l.Links[0].QR, []byte("\x89PNG")) {
		t.Error(l)
	}
	// The original is known after its tags were changed.
	b := wav(440, nil)
	x, _ := r.upload(o, "A/B/01 One.wav", b)
	r.ok(o, "PATCH", "/v1/tracks", map[string]any{"ids": []string{x.ID}, "fields": map[string]any{"title": "Other"}}, nil)
	if y, had := r.upload(o, "A/B/01 One.wav", b); !had || y.ID != x.ID {
		t.Error("taken twice", y)
	}
	r.ok(o, "POST", "/v1/tracks/trash", map[string]any{"ids": []string{x.ID}}, nil)
	if y, had := r.upload(o, "A/B/01 One.wav", b); had || y.ID == x.ID {
		t.Error("a deleted track must not block a new upload", y)
	}
}

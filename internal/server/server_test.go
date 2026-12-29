package server

import (
	"bytes"
	"context"
	"encoding/base64"
	"encoding/binary"
	"encoding/json"
	"fmt"
	"image"
	pngs "image/png"
	"io"
	"math"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"

	"ampwit-server/internal/codecs"
)

var shared = sync.OnceValues(func() (*codecs.Codecs, error) {
	return codecs.New(context.Background(), filepath.Join(os.TempDir(), "ampwit-test-cache"))
})

type rig struct {
	*Server
	t     *testing.T
	music string
	extra string
	clock time.Time
}

func start(t *testing.T) *rig {
	c, err := shared()
	if err != nil {
		t.Fatal(err)
	}
	r := &rig{t: t, music: t.TempDir(), extra: t.TempDir(), clock: time.Now()}
	r.Server, err = New(Config{Data: t.TempDir(), Music: r.music, Extra: []string{r.extra}, Name: "Home", Now: func() time.Time { return r.clock }}, c)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { r.Close() })
	return r
}

type creds struct {
	id  string
	key []byte
}

func (r *rig) do(c *creds, method, target string, body any, edit ...func(*http.Request)) *httptest.ResponseRecorder {
	var b []byte
	if body != nil {
		b, _ = json.Marshal(body)
	}
	q := httptest.NewRequest(method, target, bytes.NewReader(b))
	if c != nil {
		until := fmt.Sprint(r.clock.Add(time.Hour).Unix())
		q.Header.Set("Authorization", "Ampwit "+c.id+":"+until+":"+sign(c.key, method, target, until, b))
	}
	for _, f := range edit {
		f(q)
	}
	w := httptest.NewRecorder()
	r.ServeHTTP(w, q)
	return w
}
func (r *rig) ok(c *creds, method, target string, body, out any) {
	r.t.Helper()
	w := r.do(c, method, target, body)
	if w.Code != 200 {
		r.t.Fatalf("%s %s: %d %s", method, target, w.Code, w.Body)
	}
	if out != nil {
		if err := json.Unmarshal(w.Body.Bytes(), out); err != nil {
			r.t.Fatal(err)
		}
	}
}
func (r *rig) code(want int, c *creds, method, target string, body any, edit ...func(*http.Request)) {
	r.t.Helper()
	if w := r.do(c, method, target, body, edit...); w.Code != want {
		r.t.Errorf("%s %s: %d instead of %d: %s", method, target, w.Code, want, w.Body)
	}
}

type welcomed struct {
	Device, Key string
	Role        Role
	Addresses   []string
}

func (w welcomed) creds() *creds {
	k, _ := base64.RawURLEncoding.DecodeString(w.Key)
	return &creds{w.Device, k}
}
func (r *rig) owner() *creds {
	k, err := r.OwnerLink()
	if err != nil {
		r.t.Fatal(err)
	}
	var w welcomed
	r.ok(nil, "POST", "/v1/claim", map[string]string{"link": k, "name": "Phone"}, &w)
	return w.creds()
}

// wav is a second of a sine with a LIST INFO chunk.
func wav(freq float64, tags map[string]string) []byte {
	var pcm, info, b bytes.Buffer
	for i := range 44100 {
		v := int16(8000 * math.Sin(2*math.Pi*freq*float64(i)/44100))
		binary.Write(&pcm, binary.LittleEndian, [2]int16{v, v})
	}
	info.WriteString("INFO")
	for k, v := range tags {
		v += "\x00"
		if len(v)%2 == 1 {
			v += "\x00"
		}
		info.WriteString(k)
		binary.Write(&info, binary.LittleEndian, uint32(len(v)))
		info.WriteString(v)
	}
	b.WriteString("RIFF")
	binary.Write(&b, binary.LittleEndian, uint32(4+24+8+info.Len()+8+pcm.Len()))
	b.WriteString("WAVEfmt ")
	binary.Write(&b, binary.LittleEndian, struct {
		N          uint32
		F, C       uint16
		Rate, Bps  uint32
		Align, Bit uint16
	}{16, 1, 2, 44100, 176400, 4, 16})
	b.WriteString("LIST")
	binary.Write(&b, binary.LittleEndian, uint32(info.Len()))
	b.Write(info.Bytes())
	b.WriteString("data")
	binary.Write(&b, binary.LittleEndian, uint32(pcm.Len()))
	b.Write(pcm.Bytes())
	return b.Bytes()
}
func write(t *testing.T, file string, b []byte) {
	t.Helper()
	if err := os.MkdirAll(filepath.Dir(file), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(file, b, 0o644); err != nil {
		t.Fatal(err)
	}
}
func (r *rig) scan() {
	r.t.Helper()
	if err := r.Scan(context.Background()); err != nil {
		r.t.Fatal(err)
	}
}

func TestLink(t *testing.T) {
	r := start(t)
	k, _ := r.OwnerLink()
	r.code(401, nil, "POST", "/v1/claim", map[string]string{"link": "x" + k})
	var w welcomed
	r.ok(nil, "POST", "/v1/claim", map[string]string{"link": k, "name": "Phone\n"}, &w)
	if w.Role != Owner {
		t.Fatal(w)
	}
	r.code(401, nil, "POST", "/v1/claim", map[string]string{"link": k}) // the owner link works once
	o := w.creds()

	var l struct {
		Key   string
		Links []struct{ URL string }
	}
	q := r.do(o, "POST", "/v1/links", map[string]string{"role": "listen"}, func(q *http.Request) { q.Host = "192.168.1.5:8484" })
	json.Unmarshal(q.Body.Bytes(), &l)
	if len(l.Links) != 1 || l.Links[0].URL != "http://192.168.1.5:8484/#"+l.Key {
		t.Fatal("the link must carry the address the owner uses", l)
	}
	var a, b welcomed
	r.ok(nil, "POST", "/v1/claim", map[string]string{"link": l.Key, "name": "A"}, &a)
	r.ok(nil, "POST", "/v1/claim", map[string]string{"link": l.Key, "name": "B"}, &b) // the whole family may use it
	r.code(403, a.creds(), "GET", "/v1/devices", nil)
	r.code(403, a.creds(), "PUT", "/v1/playlists/abcdefgh", map[string]any{"name": "x"})
	r.code(403, a.creds(), "DELETE", "/v1/devices/"+b.Device, nil)
	r.code(403, a.creds(), "POST", "/v1/links", map[string]string{"role": "owner"})
	r.clock = r.clock.Add(25 * time.Hour)
	r.code(401, nil, "POST", "/v1/claim", map[string]string{"link": l.Key})
	r.ok(a.creds(), "GET", "/v1/library", nil, nil) // the phone stays connected
	r.ok(o, "DELETE", "/v1/devices/"+a.Device, nil, nil)
	r.code(401, a.creds(), "GET", "/v1/library", nil)
}

func TestSignature(t *testing.T) {
	r := start(t)
	o := r.owner()
	r.code(401, nil, "GET", "/v1/library", nil)
	r.code(401, &creds{o.id, []byte("other")}, "GET", "/v1/library", nil)
	until := fmt.Sprint(r.clock.Add(time.Hour).Unix())
	taken := func(u string) func(*http.Request) {
		return func(q *http.Request) {
			q.Header.Set("Authorization", "Ampwit "+o.id+":"+u+":"+sign(o.key, "GET", "/v1/library", u, nil))
		}
	}
	r.code(200, nil, "GET", "/v1/library", nil, taken(until))
	// A signature taken from the air opens nothing else.
	r.code(401, nil, "GET", "/v1/devices", nil, taken(until))
	r.code(401, nil, "GET", "/v1/library?since=1", nil, taken(until))
	r.code(401, nil, "POST", "/v1/scan", nil, taken(until))
	r.code(401, nil, "GET", "/v1/library", nil, taken(fmt.Sprint(r.clock.Add(-time.Second).Unix())))
	r.code(401, nil, "GET", "/v1/library", nil, taken(fmt.Sprint(r.clock.Add(72*time.Hour).Unix())))
	// The body is covered too.
	r.code(401, o, "POST", "/v1/links", map[string]string{"role": "listen"}, func(q *http.Request) { q.Body = io.NopCloser(strings.NewReader(`{"role":"owner"}`)) })
}

func TestBrowser(t *testing.T) {
	r := start(t)
	k, _ := r.OwnerLink()
	w := r.do(nil, "POST", "/v1/claim", map[string]string{"link": k, "name": "Mac", "kind": "web"})
	c := w.Result().Cookies()
	if w.Code != 200 || strings.Contains(w.Body.String(), `"key"`) || len(c) != 1 || !c[0].HttpOnly || c[0].SameSite != http.SameSiteStrictMode {
		t.Fatal(w.Code, w.Body, c)
	}
	with := func(origin string) func(*http.Request) {
		return func(q *http.Request) {
			q.AddCookie(c[0])
			if origin != "" {
				q.Header.Set("Origin", origin)
			}
		}
	}
	r.code(200, nil, "GET", "/v1/library", nil, with(""))
	r.code(200, nil, "POST", "/v1/links", map[string]string{"role": "add"}, with("http://example.com"))
	r.code(401, nil, "POST", "/v1/links", map[string]string{"role": "add"}, with("https://evil.example"))
	r.code(401, nil, "POST", "/v1/links", map[string]string{"role": "add"}, func(q *http.Request) { with("")(q); q.Header.Set("Sec-Fetch-Site", "same-site") })
}

func TestAsk(t *testing.T) {
	r := start(t)
	r.code(409, nil, "POST", "/v1/ask", map[string]string{"name": "Phone"})
	o := r.owner()
	var x struct{ ID, Secret, Code string }
	r.ok(nil, "POST", "/v1/ask", map[string]string{"name": "Phone"}, &x)
	if w := r.do(nil, "POST", "/v1/ask/"+x.ID, map[string]string{"secret": x.Secret}); !strings.Contains(w.Body.String(), "waiting") {
		t.Fatal(w.Body)
	}
	var l []struct{ ID, Name, Code string }
	r.ok(o, "GET", "/v1/asks", nil, &l)
	if len(l) != 1 || l[0].Code != x.Code {
		t.Fatal(l)
	}
	r.ok(o, "POST", "/v1/asks/"+x.ID, map[string]string{"role": "listen"}, nil)
	r.code(403, nil, "POST", "/v1/ask/"+x.ID, map[string]string{"secret": "guess"})
	var w welcomed
	r.ok(nil, "POST", "/v1/ask/"+x.ID, map[string]string{"secret": x.Secret}, &w)
	r.ok(w.creds(), "GET", "/v1/library", nil, nil)
	r.code(403, nil, "POST", "/v1/ask/"+x.ID, map[string]string{"secret": x.Secret}) // handed over once

	for range maxAsks {
		r.ok(nil, "POST", "/v1/ask", map[string]string{"name": "?"}, &x)
	}
	r.code(429, nil, "POST", "/v1/ask", map[string]string{"name": "?"})
	r.ok(o, "POST", "/v1/asks/"+x.ID, map[string]string{"role": "no"}, nil)
	r.code(403, nil, "POST", "/v1/ask/"+x.ID, map[string]string{"secret": x.Secret})
	r.clock = r.clock.Add(askLife + time.Second)
	r.ok(nil, "POST", "/v1/ask", map[string]string{"name": "?"}, nil)
}

func (r *rig) library(c *creds, since int64) Library {
	r.t.Helper()
	var l Library
	r.ok(c, "GET", fmt.Sprintf("/v1/library?since=%d", since), nil, &l)
	return l
}

func TestLibrary(t *testing.T) {
	r := start(t)
	o := r.owner()
	jpeg := append([]byte{0xFF, 0xD8, 0xFF, 0xE0}, bytes.Repeat([]byte{1}, 100)...)
	a := wav(440, map[string]string{"INAM": "Première", "IART": "Тестер", "IPRD": "Album"})
	write(t, r.music+"/Artist/One/01 - First.wav", a)
	write(t, r.music+"/Artist/One/cover.jpg", jpeg)
	write(t, r.music+"/Artist/One/.hidden.wav", a)
	write(t, r.extra+"/Band/Two/03 - Third.wav", wav(220, nil))
	write(t, r.music+"/broken.flac", []byte("fLaC not really"))
	os.Symlink("/etc", r.music+"/etc")
	r.scan()

	l := r.library(o, 0)
	by := map[string]Track{}
	for _, x := range l.Tracks {
		by[x.Path] = x
	}
	one, two := by["Artist/One/01 - First.wav"], by["Band/Two/03 - Third.wav"]
	if len(l.Tracks) != 3 || one.Title != "Première" || one.Artist != "Тестер" || one.DurationMs != 1000 || one.Rate != 44100 || !one.Lossless || one.Cover == "" || !by["broken.flac"].Error {
		t.Fatalf("%+v", l.Tracks)
	}
	if two.Title != "Third" || two.TrackNo != 3 || two.Artist != "Band" || two.Album != "Two" {
		t.Fatalf("names must come from the folders: %+v", two)
	}
	if w := r.do(o, "GET", "/v1/covers/"+one.Cover, nil); !bytes.Equal(w.Body.Bytes(), jpeg) || w.Header().Get("Content-Type") != "image/jpeg" {
		t.Error("cover", w.Code, w.Header())
	}
	big := image.NewRGBA(image.Rect(0, 0, 2400, 1200))
	var png bytes.Buffer
	pngEncode(&png, big)
	if w := r.do(o, "GET", "/v1/covers/"+r.saveCover(png.Bytes())+"?size=800", nil); w.Header().Get("Content-Type") != "image/jpeg" {
		t.Fatal(w.Code, w.Header())
	} else if c, _, err := image.DecodeConfig(w.Body); err != nil || c.Width != 800 || c.Height != 400 {
		t.Fatal(c, err)
	}
	if w := r.do(o, "GET", "/v1/covers/"+one.Cover+"?size=800", nil); !bytes.Equal(w.Body.Bytes(), jpeg) {
		t.Fatal("a small or unreadable picture stays as it is")
	}
	r.code(404, o, "GET", "/v1/covers/..%2Fampwit.db", nil)

	// Files by content, in pieces.
	w := r.do(o, "GET", "/v1/files/"+one.Sha256, nil, func(q *http.Request) { q.Header.Set("Range", "bytes=100-199") })
	if w.Code != 206 || !bytes.Equal(w.Body.Bytes(), a[100:200]) {
		t.Error("range", w.Code)
	}
	r.code(401, nil, "GET", "/v1/files/"+one.Sha256, nil)

	if x := r.library(o, l.Rev); len(x.Tracks)+len(x.Gone) != 0 {
		t.Error("nothing changed, nothing to send", x)
	}
	r.scan()
	if x := r.library(o, l.Rev); x.Rev != l.Rev {
		t.Error("a scan without changes must not touch the database")
	}

	// Playlist, its .m3u8, and a moved file that stays in it.
	r.ok(o, "PUT", "/v1/playlists/playlist1", map[string]any{"name": "Road / trip", "items": []string{one.ID, two.ID}}, nil)
	r.code(400, o, "PUT", "/v1/playlists/playlist2", map[string]any{"name": "x", "items": []string{"nope"}})
	m, err := os.ReadFile(r.music + "/Playlists/Road trip.m3u8")
	if err != nil || !strings.Contains(string(m), "../Artist/One/01 - First.wav") || !strings.Contains(string(m), "/Band/Two/03 - Third.wav") {
		t.Error("m3u8", err, string(m))
	}
	os.MkdirAll(r.music+"/New", 0o755)
	os.Rename(r.music+"/Artist/One/01 - First.wav", r.music+"/New/renamed.wav")
	before := r.library(o, 0).Rev
	r.scan()
	x := r.library(o, before)
	if len(x.Tracks) != 1 || x.Tracks[0].ID != one.ID || x.Tracks[0].Path != "New/renamed.wav" || len(x.Gone) != 0 {
		t.Errorf("a moved file keeps its id: %+v", x)
	}

	os.Remove(r.music + "/New/renamed.wav")
	r.scan()
	if y := r.library(o, x.Rev); len(y.Gone) != 1 || y.Gone[0] != one.ID {
		t.Errorf("deleted: %+v", y)
	}
	r.code(404, o, "GET", "/v1/files/"+one.Sha256, nil)

	// Changed after the scan: never serve other content under the old hash.
	write(t, r.extra+"/Band/Two/03 - Third.wav", wav(330, nil))
	r.code(404, o, "GET", "/v1/files/"+two.Sha256, nil)
	r.scan()

	// A disk that went away is not a deleted collection.
	os.Rename(r.extra+"/Band", r.music+"/../away")
	rev := r.library(o, 0).Rev
	r.scan()
	if y := r.library(o, rev); len(y.Gone) != 0 {
		t.Error("an empty disk must keep its tracks")
	}
	r.code(410, o, "GET", "/v1/library?since=999999", nil)

	r.ok(o, "DELETE", "/v1/playlists/playlist1", nil, nil)
	if _, err := os.Stat(r.music + "/Playlists/Road trip.m3u8"); err == nil {
		t.Error("the .m3u8 of a deleted playlist stays")
	}
}

func TestTranscode(t *testing.T) {
	c, err := shared()
	if err != nil {
		t.Fatal(err)
	}
	dir := t.TempDir()
	src := wav(440, nil)
	write(t, dir+"/a.wav", src)
	ctx := context.Background()
	if err = c.Transcode(ctx, dir+"/a.wav", 0, "flac", dir+"/a.flac"); err != nil {
		t.Fatal(err)
	}
	if i, err := c.Probe(ctx, dir+"/a.flac"); err != nil || i.Format != "flac" || i.DurationMs != 1000 {
		t.Fatal(i, err)
	}
	if err = c.Transcode(ctx, dir+"/a.flac", 0, "wav", dir+"/b.wav"); err != nil {
		t.Fatal(err)
	}
	b, _ := os.ReadFile(dir + "/b.wav")
	// 24 bits back: compare the upper 16 with the source.
	in, out := src[len(src)-44100*4:], b[len(b)-44100*6:]
	for i := range 44100 * 2 {
		if in[i*2] != out[i*3+1] || in[i*2+1] != out[i*3+2] || out[i*3] != 0 {
			t.Fatal("sample", i)
		}
	}
	write(t, dir+"/bad.flac", []byte("nothing"))
	if err = c.Transcode(ctx, dir+"/bad.flac", 0, "flac", dir+"/c.flac"); err == nil {
		t.Error("a broken file must fail")
	}
	if l, _ := filepath.Glob(dir + "/.codecs-*"); len(l) != 0 {
		t.Error("left behind", l)
	}
}

func pngEncode(w *bytes.Buffer, m image.Image) { pngs.Encode(w, m) }

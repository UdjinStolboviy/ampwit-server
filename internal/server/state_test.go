package server

import (
	"bytes"
	"crypto/md5"
	"encoding/json"
	"encoding/xml"
	"fmt"
	"net/http/httptest"
	"net/url"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

func (r *rig) join(by *creds, body map[string]any) *creds {
	r.t.Helper()
	var l struct{ Key string }
	r.ok(by, "POST", "/v1/links", body, &l)
	var w welcomed
	r.ok(nil, "POST", "/v1/claim", map[string]string{"link": l.Key, "name": "Phone"}, &w)
	return w.creds()
}
func (r *rig) putState(c *creds, body string) int {
	target := "/v1/state/" + hashOf(body)
	q := httptest.NewRequest("PUT", target, strings.NewReader(body))
	until := fmt.Sprint(r.clock.Add(time.Hour).Unix())
	q.Header.Set("Authorization", "Ampwit "+c.id+":"+until+":"+sign(c.key, "PUT", target, until, nil))
	w := httptest.NewRecorder()
	r.ServeHTTP(w, q)
	return w.Code
}

func TestState(t *testing.T) {
	r := start(t)
	a := r.owner()
	b := r.join(a, map[string]any{"mine": true})
	guest := r.join(a, map[string]any{"role": "listen"})
	guest2 := r.join(guest, map[string]any{"mine": true})
	r.code(403, guest, "POST", "/v1/links", map[string]any{"role": "listen"})
	type state struct {
		Device, Name, Sha256 string
		Size                 int64
	}
	see := func(c *creds) (out []state) { r.t.Helper(); r.ok(c, "GET", "/v1/state", nil, &out); return }
	if n := r.putState(a, `{"x":1}`); n != 200 {
		t.Fatal(n)
	}
	if n := r.putState(guest, `{"y":1}`); n != 200 {
		t.Fatal(n)
	}
	if l := see(b); len(l) != 1 || l[0].Device != a.id || l[0].Size != 7 || l[0].Sha256 != hashOf(`{"x":1}`) {
		t.Error("my other phone", l)
	}
	if l := see(a); len(l) != 0 {
		t.Error("own state is not news", l)
	}
	if l := see(guest2); len(l) != 1 || l[0].Device != guest.id {
		t.Error("the guest's other phone", l)
	}
	if w := r.do(b, "GET", "/v1/state/"+hashOf(`{"x":1}`), nil); w.Body.String() != `{"x":1}` {
		t.Error(w.Code, w.Body)
	}
	r.code(404, guest, "GET", "/v1/state/"+hashOf(`{"x":1}`), nil)
	// A lost phone is removed; what it knew waits for the next one.
	r.ok(b, "DELETE", "/v1/devices/"+a.id, nil, nil)
	if l := see(r.join(b, map[string]any{"mine": true})); len(l) != 1 || l[0].Device != a.id {
		t.Error("after losing a phone", l)
	}
	r.putState(b, `{"z":1}`)
	r.ok(b, "DELETE", "/v1/state", nil, nil)
	r.clock = r.clock.AddDate(0, 0, stateDays+1)
	r.tidy()
	if l := see(b); len(l) != 0 {
		t.Error("forgotten", l)
	}
}

func TestBackup(t *testing.T) {
	r := start(t)
	for range backups + 3 {
		r.tidy()
		r.tidy()
		r.clock = r.clock.AddDate(0, 0, 1)
	}
	l, _ := filepath.Glob(filepath.Join(r.cfg.Data, backupDir, "*"))
	if len(l) != backups {
		t.Fatal(l)
	}
	if i, _ := os.Stat(l[0]); i.Mode().Perm() != 0o600 {
		t.Error(i.Mode())
	}
	// It is a database one can start from, and an older one gets the new columns.
	dir := t.TempDir()
	b, _ := os.ReadFile(l[backups-1])
	os.WriteFile(filepath.Join(dir, "ampwit.db"), b, 0o600)
	db, err := openStore(dir)
	if err != nil {
		t.Fatal(err)
	}
	for _, q := range []string{"ALTER TABLE devices DROP COLUMN person", "ALTER TABLE links DROP COLUMN person", "INSERT INTO devices VALUES ('d1', 'Old', 'app', 'owner', x'00', 1, 1)"} {
		if _, err := db.Exec(q); err != nil {
			t.Fatal(err)
		}
	}
	db.Close()
	if db, err = openStore(dir); err != nil {
		t.Fatal(err)
	}
	defer db.Close()
	var person string
	if err := db.QueryRow("SELECT person FROM devices").Scan(&person); err != nil || person != "d1" {
		t.Error(person, err)
	}
}

func TestSubsonic(t *testing.T) {
	r := start(t)
	o := r.owner()
	jpeg := append([]byte{0xFF, 0xD8, 0xFF, 0xE0}, bytes.Repeat([]byte{1}, 100)...)
	write(t, r.music+"/A/One/01.wav", wav(440, map[string]string{"INAM": "Перша", "IART": "Гурт; Гість", "IPRD": "Один", "IGNR": "Rock", "ITRK": "1"}))
	write(t, r.music+"/A/One/02.wav", wav(441, map[string]string{"INAM": "Second & <b>", "IART": "Гурт", "IPRD": "Один", "IGNR": "Rock; Jazz", "ITRK": "2"}))
	write(t, r.music+"/A/One/cover.jpg", jpeg)
	write(t, r.music+"/03.wav", wav(442, map[string]string{"INAM": "Alone", "IART": "Zed"}))
	r.scan()
	var p struct{ User, Password string }
	r.ok(o, "POST", "/v1/players", map[string]string{"name": "Car"}, &p)
	call := func(method, args string) *httptest.ResponseRecorder {
		w := httptest.NewRecorder()
		h := md5.Sum([]byte(p.Password + "salt"))
		r.ServeHTTP(w, httptest.NewRequest("GET", fmt.Sprintf("/rest/%s.view?u=%s&t=%x&s=salt&v=1.16.1&c=test&%s", method, p.User, h, args), nil))
		return w
	}
	type song struct{ ID, Title, Album, Artist, CoverArt, Starred string }
	type album struct {
		ID, Name, Artist, CoverArt string
		SongCount                  int
		Song                       []song
	}
	type answer struct {
		Status        string
		Error         struct{ Code int }
		AlbumList2    struct{ Album []album }
		Album         album
		SearchResult3 struct {
			Song  []song
			Album []album
		}
		Artists struct {
			Index []struct {
				Name   string
				Artist []struct{ ID, Name string }
			}
		}
		Playlists struct {
			Playlist []struct {
				ID, Name  string
				SongCount int
			}
		}
		Playlist struct {
			ID    string
			Entry []song
		}
		Starred2 struct{ Song []song }
		Genres   struct {
			Genre []struct {
				Value     string
				SongCount int
			}
		}
	}
	ask := func(method, args string) answer {
		t.Helper()
		var a struct {
			R answer `json:"subsonic-response"`
		}
		if w := call(method, "f=json&"+args); w.Code != 200 || json.Unmarshal(w.Body.Bytes(), &a) != nil {
			t.Fatal(method, w.Code, w.Body)
		}
		return a.R
	}
	if a := ask("ping", ""); a.Status != "ok" {
		t.Fatal(a)
	}
	l := ask("getAlbumList2", "type=alphabeticalByName").AlbumList2.Album
	if len(l) != 2 || l[0].Name != "Alone" || l[1].Artist != "Гурт" || l[1].SongCount != 2 || l[1].CoverArt == "" {
		t.Fatal(l)
	}
	a := ask("getAlbum", "id="+l[1].ID).Album
	if len(a.Song) != 2 || a.Song[0].Title != "Перша" {
		t.Fatal(a)
	}
	if x := ask("search3", "query="+url.QueryEscape("перша гурт")).SearchResult3; len(x.Song) != 1 || len(x.Album) != 0 {
		t.Error(x)
	}
	if x := ask("search3", "query=%22%22&songCount=2&songOffset=2").SearchResult3; len(x.Song) != 1 {
		t.Error("empty search means everything", x)
	}
	if x := ask("getArtists", "").Artists.Index; len(x) != 2 || x[0].Name != "Z" || x[1].Artist[0].Name != "Гурт" {
		t.Error(x)
	}
	if x := ask("getGenres", "").Genres.Genre; len(x) != 2 || x[1].Value != "Rock" || x[1].SongCount != 2 {
		t.Error(x)
	}
	one, two := a.Song[0].ID, a.Song[1].ID
	made := ask("createPlaylist", "name=Mix&songId="+one+"&songId="+two).Playlist
	if len(made.Entry) != 2 {
		t.Fatal(made)
	}
	if a := ask("updatePlaylist", "playlistId="+made.ID+"&songIndexToRemove=0&songIdToAdd="+one); a.Status != "ok" {
		t.Error(a)
	}
	if x := ask("getPlaylist", "id="+made.ID).Playlist.Entry; len(x) != 2 || x[0].ID != two || x[1].ID != one {
		t.Error(x)
	}
	if x := r.library(o, 0).Playlists; len(x) != 1 || x[0].Name != "Mix" {
		t.Error("the app sees it too", x)
	}
	ask("deletePlaylist", "id="+made.ID)
	if x := ask("getPlaylists", "").Playlists.Playlist; len(x) != 0 {
		t.Error(x)
	}
	ask("star", "id="+one)
	if x := ask("getStarred2", "").Starred2.Song; len(x) != 1 || x[0].ID != one || x[0].Starred == "" {
		t.Error(x)
	}
	ask("unstar", "id="+one)
	if x := ask("getStarred2", "").Starred2.Song; len(x) != 0 {
		t.Error(x)
	}
	if w := call("stream", "id="+one); w.Code != 200 || w.Header().Get("Content-Type") != "audio/wav" || w.Body.String()[:4] != "RIFF" {
		t.Error("original", w.Code, w.Header())
	}
	if w := call("stream", "id="+one+"&maxBitRate=192"); w.Code != 200 || w.Body.String()[:4] != "OggS" {
		t.Error("compact", w.Code, w.Header())
	}
	if w := call("getCoverArt", "id="+l[1].ID); w.Code != 200 || !bytes.Equal(w.Body.Bytes(), jpeg) {
		t.Error("cover", w.Code)
	}
	if a := ask("getAlbum", "id=no"); a.Status != "failed" || a.Error.Code != 70 {
		t.Error(a)
	}
	// XML is what old players read.
	var x struct {
		Status string `xml:"status,attr"`
		Album  struct {
			Song []struct {
				Title string `xml:"title,attr"`
			} `xml:"song"`
		} `xml:"album"`
	}
	if err := xml.Unmarshal(call("getAlbum", "id="+l[1].ID).Body.Bytes(), &x); err != nil || x.Status != "ok" || len(x.Album.Song) != 2 || x.Album.Song[1].Title != "Second & <b>" {
		t.Error(err, x)
	}
	// Nobody else gets in: a wrong password, a phone's key, a removed player.
	p.Password += "x"
	if a := ask("ping", ""); a.Error.Code != 40 {
		t.Error(a)
	}
	p.Password = strings.TrimSuffix(p.Password, "x")
	r.code(401, &creds{id: p.User, key: []byte(p.Password)}, "GET", "/v1/library", nil)
	r.ok(o, "DELETE", "/v1/devices/"+p.User, nil, nil)
	if a := ask("ping", ""); a.Error.Code != 40 {
		t.Error(a)
	}
}

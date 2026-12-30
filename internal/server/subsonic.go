package server

import (
	"cmp"
	"crypto/md5"
	"crypto/rand"
	"crypto/subtle"
	"database/sql"
	"encoding/hex"
	"encoding/json"
	"encoding/xml"
	"fmt"
	"maps"
	mrand "math/rand/v2"
	"net/http"
	"os"
	"path"
	"path/filepath"
	"regexp"
	"slices"
	"strconv"
	"strings"
	"sync"
	"time"
	"unicode"

	"golang.org/x/text/unicode/norm"
)

// OpenSubsonic: other players may use the same library. They get a name and a password of their own (a device of kind
// "player"), never a person's key, and are disconnected on the same page as phones. The protocol sends the password or an
// MD5 of it, so outside the house it is only as safe as the https in front of us.

const subsonicVersion = "1.16.1"

type obj = map[string]any

// ── Library in their terms ──

type subAlbum struct {
	id, name, artist, artistID, cover, genre string
	year                                     int
	created                                  int64
	ms                                       int64
	tracks                                   []*Track
}
type subArtist struct {
	id, name string
	albums   []*subAlbum
}
type subIndex struct {
	rev     int64
	tracks  map[string]*Track
	order   []*Track
	albumOf map[string]*subAlbum // by track id
	albums  []*subAlbum
	album   map[string]*subAlbum
	artists []*subArtist
	artist  map[string]*subArtist
	lists   []Playlist
}
type subsonic struct {
	mu    sync.Mutex
	index *subIndex
}

var isMark = func(r rune) bool { return unicode.Is(unicode.M, r) }
var spaces = regexp.MustCompile(`\s+`)

func foldName(s string) string {
	return strings.TrimSpace(spaces.ReplaceAllString(strings.ToLower(strings.Map(func(r rune) rune {
		if isMark(r) {
			return -1
		}
		return r
	}, norm.NFKD.String(s))), " "))
}

var several = regexp.MustCompile(`(?i)\s*(?:;|\x00|\s/\s|\s(?:feat\.?|ft\.?|featuring)\s)\s*`)

func firstArtist(s string) string {
	for _, x := range several.Split(s, -1) {
		if x = strings.TrimSpace(x); x != "" {
			return x
		}
	}
	return ""
}

// catalogue is rebuilt when the library changed.
func (s *Server) catalogue() (*subIndex, error) {
	s.sub.mu.Lock()
	defer s.sub.mu.Unlock()
	v, err := getMeta(s.db, "rev")
	if err != nil {
		return nil, err
	}
	rev, _ := strconv.ParseInt(v, 10, 64)
	if s.sub.index != nil && s.sub.index.rev == rev {
		return s.sub.index, nil
	}
	l, err := s.library(0)
	if err != nil {
		return nil, err
	}
	x := &subIndex{rev: l.Rev, tracks: map[string]*Track{}, albumOf: map[string]*subAlbum{}, album: map[string]*subAlbum{}, artist: map[string]*subArtist{}, lists: l.Playlists}
	// Albums are the same as in the app and on the page (lib.js).
	for i := range l.Tracks {
		t := &l.Tracks[i]
		if t.Error {
			continue
		}
		x.tracks[t.ID] = t
		x.order = append(x.order, t)
		key, name := "track:"+t.ID, t.Album
		if t.Album != "" {
			by := "dir:" + t.Root + "/" + path.Dir(t.Path)
			if t.AlbumArtist != "" {
				by = foldName(t.AlbumArtist)
			}
			key = foldName(t.Album) + "|" + by
		} else {
			// Their apps walk albums only: a single track is an album of one.
			name = t.Title
		}
		id := "al-" + hashOf(key)[:20]
		a := x.album[id]
		if a == nil {
			a = &subAlbum{id: id, name: name}
			x.album[id] = a
			x.albums = append(x.albums, a)
		}
		a.tracks = append(a.tracks, t)
		x.albumOf[t.ID] = a
	}
	for _, a := range x.albums {
		slices.SortStableFunc(a.tracks, func(p, q *Track) int {
			return cmp.Or(cmp.Compare(max(1, p.DiscNo), max(1, q.DiscNo)), cmp.Compare(p.TrackNo, q.TrackNo), cmp.Compare(foldName(p.Title), foldName(q.Title)))
		})
		names := map[string]bool{}
		for _, t := range a.tracks {
			names[foldName(firstArtist(cmp.Or(t.AlbumArtist, t.Artist)))] = true
			a.ms += t.DurationMs
			a.created = max(a.created, t.Created)
			a.cover, a.genre = cmp.Or(a.cover, t.Cover), cmp.Or(a.genre, t.Genre)
			if t.Year > 0 && (a.year == 0 || t.Year < a.year) {
				a.year = t.Year
			}
		}
		switch t := a.tracks[0]; {
		case t.AlbumArtist != "":
			a.artist = t.AlbumArtist
		case len(names) > 1:
			a.artist = "Various Artists"
		default:
			a.artist = cmp.Or(firstArtist(t.Artist), "?")
		}
		a.artistID = "ar-" + hashOf(foldName(a.artist))[:20]
		p := x.artist[a.artistID]
		if p == nil {
			p = &subArtist{id: a.artistID, name: a.artist}
			x.artist[p.id] = p
			x.artists = append(x.artists, p)
		}
		p.albums = append(p.albums, a)
	}
	slices.SortFunc(x.albums, func(p, q *subAlbum) int { return cmp.Compare(foldName(p.name), foldName(q.name)) })
	slices.SortFunc(x.artists, func(p, q *subArtist) int { return cmp.Compare(foldName(p.name), foldName(q.name)) })
	for _, p := range x.artists {
		slices.SortFunc(p.albums, func(a, b *subAlbum) int { return cmp.Or(cmp.Compare(a.year, b.year), cmp.Compare(a.name, b.name)) })
	}
	s.sub.index = x
	return x, nil
}

func date(sec int64) string { return time.Unix(sec, 0).UTC().Format(time.RFC3339) }

// ── One request ──

type subCall struct {
	s     *Server
	w     http.ResponseWriter
	r     *http.Request
	d     *Device
	x     *subIndex
	stars map[string]int64
}
type subError struct {
	code int
	text string
}

func (e subError) Error() string { return e.text }

var noData = subError{70, "Not found"}

func (c *subCall) get(k string) string { return c.r.Form.Get(k) }
func (c *subCall) num(k string, def, most int) int {
	n, err := strconv.Atoi(c.get(k))
	if err != nil || n < 0 {
		return def
	}
	return min(n, most)
}
func page[T any](l []T, from, n int) []T { return l[min(from, len(l)):min(from+n, len(l))] }

func (c *subCall) star(o obj, id string) obj {
	if at, ok := c.stars[id]; ok {
		o["starred"] = date(at)
	}
	return o
}
func (c *subCall) song(t *Track) obj {
	a := c.x.albumOf[t.ID]
	ext := strings.TrimPrefix(strings.ToLower(path.Ext(t.Path)), ".")
	o := obj{"id": t.ID, "parent": a.id, "isDir": false, "title": t.Title, "album": a.name, "artist": t.Artist, "albumId": a.id, "artistId": a.artistID, "displayAlbumArtist": a.artist, "size": t.Size, "suffix": ext,
		"contentType": cmp.Or(webTypes[t.Format], "application/octet-stream"), "duration": (t.DurationMs + 500) / 1000, "bitRate": t.Kbps, "samplingRate": t.Rate, "channelCount": t.Channels, "path": t.Path, "type": "music", "mediaType": "song", "isVideo": false, "created": date(t.Created)}
	if webTypes[t.Format] == "" {
		o["transcodedContentType"], o["transcodedSuffix"] = "audio/flac", "flac"
	}
	for k, n := range map[string]int{"track": t.TrackNo, "discNumber": t.DiscNo, "year": t.Year, "bitDepth": t.Bits} {
		if n > 0 {
			o[k] = n
		}
	}
	for k, v := range map[string]string{"genre": t.Genre, "coverArt": cmp.Or(t.Cover, a.cover), "comment": t.Comment, "displayComposer": t.Composer} {
		if v != "" {
			o[k] = v
		}
	}
	if t.TrackDb != nil {
		g := obj{"trackGain": *t.TrackDb, "trackPeak": t.Peak}
		if t.AlbumDb != nil {
			g["albumGain"] = *t.AlbumDb
		}
		o["replayGain"] = g
	}
	return c.star(o, t.ID)
}
func (c *subCall) songs(l []*Track) []obj {
	out := make([]obj, len(l))
	for i, t := range l {
		out[i] = c.song(t)
	}
	return out
}
func (c *subCall) album(a *subAlbum) obj {
	o := obj{"id": a.id, "parent": a.artistID, "isDir": true, "name": a.name, "title": a.name, "album": a.name, "artist": a.artist, "artistId": a.artistID, "songCount": len(a.tracks), "duration": a.ms / 1000, "created": date(a.created)}
	if a.cover != "" {
		o["coverArt"] = a.cover
	}
	if a.year > 0 {
		o["year"] = a.year
	}
	if a.genre != "" {
		o["genre"] = a.genre
	}
	return c.star(o, a.id)
}
func (c *subCall) albums(l []*subAlbum) []obj {
	out := make([]obj, len(l))
	for i, a := range l {
		out[i] = c.album(a)
	}
	return out
}
func (c *subCall) artist(p *subArtist) obj {
	o := obj{"id": p.id, "name": p.name, "albumCount": len(p.albums)}
	for _, a := range p.albums {
		if a.cover != "" {
			o["coverArt"] = a.cover
			break
		}
	}
	return c.star(o, p.id)
}
func (c *subCall) indexes() []obj {
	by := map[string][]obj{}
	for _, p := range c.x.artists {
		k := "#"
		if r := []rune(foldName(p.name)); len(r) > 0 && unicode.IsLetter(r[0]) {
			k = string(unicode.ToUpper(r[0]))
		}
		by[k] = append(by[k], c.artist(p))
	}
	out := []obj{}
	for _, k := range slices.Sorted(maps.Keys(by)) {
		out = append(out, obj{"name": k, "artist": by[k]})
	}
	return out
}
func (c *subCall) playlist(p Playlist, full bool) obj {
	var ms int64
	list := []*Track{}
	for _, id := range p.Items {
		if t := c.x.tracks[id]; t != nil {
			list = append(list, t)
			ms += t.DurationMs
		}
	}
	at := time.UnixMilli(p.Updated).UTC().Format(time.RFC3339)
	o := obj{"id": p.ID, "name": p.Name, "songCount": len(list), "duration": ms / 1000, "created": at, "changed": at, "public": true, "owner": c.d.ID}
	if full {
		o["entry"] = c.songs(list)
	}
	return o
}

var subGenres = regexp.MustCompile(`\s*[;,/]\s*`)

func genresOf(t *Track) []string { return subGenres.Split(t.Genre, -1) }

func (c *subCall) list() ([]*subAlbum, error) {
	l := slices.Clone(c.x.albums)
	switch kind := c.get("type"); kind {
	case "random":
		mrand.Shuffle(len(l), func(i, j int) { l[i], l[j] = l[j], l[i] })
	case "newest", "recent", "frequent", "highest":
		// We do not follow what each person plays, so these are all "recently added".
		slices.SortStableFunc(l, func(a, b *subAlbum) int { return cmp.Compare(b.created, a.created) })
	case "alphabeticalByArtist":
		slices.SortStableFunc(l, func(a, b *subAlbum) int { return cmp.Compare(foldName(a.artist), foldName(b.artist)) })
	case "alphabeticalByName", "":
	case "starred":
		l = slices.DeleteFunc(l, func(a *subAlbum) bool { return c.stars[a.id] == 0 })
	case "byYear":
		from, to := c.num("fromYear", 0, 9999), c.num("toYear", 9999, 9999)
		l = slices.DeleteFunc(l, func(a *subAlbum) bool { return a.year < min(from, to) || a.year > max(from, to) })
		slices.SortStableFunc(l, func(a, b *subAlbum) int {
			if from > to {
				a, b = b, a
			}
			return cmp.Compare(a.year, b.year)
		})
	case "byGenre":
		g := foldName(c.get("genre"))
		l = slices.DeleteFunc(l, func(a *subAlbum) bool {
			return !slices.ContainsFunc(a.tracks, func(t *Track) bool {
				return slices.ContainsFunc(genresOf(t), func(x string) bool { return foldName(x) == g })
			})
		})
	default:
		return nil, subError{10, "Unknown list"}
	}
	return page(l, c.num("offset", 0, 1<<30), c.num("size", 10, 500)), nil
}

func (c *subCall) search() (artists []*subArtist, albums []*subAlbum, songs []*Track) {
	words := strings.Fields(foldName(strings.Trim(c.get("query"), `"* `)))
	has := func(s string) bool {
		s = foldName(s)
		return !slices.ContainsFunc(words, func(w string) bool { return !strings.Contains(s, w) })
	}
	for _, p := range c.x.artists {
		if has(p.name) {
			artists = append(artists, p)
		}
	}
	for _, a := range c.x.albums {
		if has(a.name + " " + a.artist) {
			albums = append(albums, a)
		}
	}
	for _, t := range c.x.order {
		if has(t.Title + " " + t.Artist + " " + t.Album) {
			songs = append(songs, t)
		}
	}
	return page(artists, c.num("artistOffset", 0, 1<<30), c.num("artistCount", 20, 500)), page(albums, c.num("albumOffset", 0, 1<<30), c.num("albumCount", 20, 500)), page(songs, c.num("songOffset", 0, 1<<30), c.num("songCount", 20, 500))
}
func (c *subCall) artistList(l []*subArtist) []obj {
	out := make([]obj, len(l))
	for i, p := range l {
		out[i] = c.artist(p)
	}
	return out
}
func (c *subCall) starred() obj {
	songs, albums, artists := []obj{}, []obj{}, []obj{}
	for id := range c.stars {
		if t := c.x.tracks[id]; t != nil {
			songs = append(songs, c.song(t))
		} else if a := c.x.album[id]; a != nil {
			albums = append(albums, c.album(a))
		} else if p := c.x.artist[id]; p != nil {
			artists = append(artists, c.artist(p))
		}
	}
	for _, l := range [][]obj{songs, albums, artists} {
		slices.SortFunc(l, func(a, b obj) int { return cmp.Compare(b["starred"].(string), a["starred"].(string)) })
	}
	return obj{"song": songs, "album": albums, "artist": artists}
}
func (c *subCall) setStars(on bool) error {
	for _, k := range []string{"id", "albumId", "artistId"} {
		for _, id := range c.r.Form[k] {
			if c.x.tracks[id] == nil && c.x.album[id] == nil && c.x.artist[id] == nil {
				return noData
			}
			var err error
			if on {
				_, err = c.s.db.Exec("INSERT OR IGNORE INTO stars VALUES (?, ?, ?)", c.d.Person, id, c.s.now().Unix())
			} else {
				_, err = c.s.db.Exec("DELETE FROM stars WHERE person = ? AND id = ?", c.d.Person, id)
			}
			if err != nil {
				return err
			}
		}
	}
	return nil
}

func (c *subCall) findList(id string) (Playlist, error) {
	for _, p := range c.x.lists {
		if p.ID == id {
			return p, nil
		}
	}
	return Playlist{}, noData
}

// keepList stores a playlist the way the page does and answers with it.
func (c *subCall) keepList(p Playlist) (obj, error) {
	if rank[c.d.Role] < rank[Add] {
		return nil, subError{50, "Not allowed"}
	}
	for _, id := range p.Items {
		if c.x.tracks[id] == nil {
			return nil, noData
		}
	}
	saved, err := c.s.putPlaylist(p.ID, p.Name, p.Items)
	if err != nil {
		return nil, err
	}
	return c.playlist(*saved, true), nil
}

// stream gives the original unless the app asks for less or could not play it anyway.
func (c *subCall) stream(download bool) error {
	t := c.x.tracks[c.get("id")]
	if t == nil {
		return noData
	}
	format, limit := c.get("format"), c.num("maxBitRate", 0, 1<<20)
	raw := download || format == "raw"
	send := func(name, kind string) error {
		f, err := os.Open(name)
		if err != nil {
			return err
		}
		defer f.Close()
		c.w.Header().Set("Content-Type", kind)
		http.ServeContent(c.w, c.r, "", time.Time{}, f)
		return nil
	}
	if !raw && t.compactable() && (format == "opus" || format == "ogg" || (limit > 0 && limit < t.Kbps)) {
		j := c.s.compact(t)
		select {
		case <-j.done:
			c.s.forget(t.Sha256, j)
			if j.err == nil {
				return send(c.s.compactName(t.Sha256), "audio/ogg")
			}
		case <-c.r.Context().Done():
			return c.r.Context().Err()
		}
	}
	if !raw && webTypes[t.Format] == "" {
		if p, err := c.s.converted(c.r, t); err == nil {
			return send(p, "audio/flac")
		}
	}
	if download {
		c.r.URL.RawQuery = "save=1"
	} else {
		c.r.URL.RawQuery = ""
	}
	c.w.Header().Set("Content-Type", cmp.Or(webTypes[t.Format], "application/octet-stream"))
	c.r.SetPathValue("sha", t.Sha256)
	if _, err := c.s.file(c.w, c.r, c.d); err == missing {
		return noData
	} else {
		return err
	}
}
func (c *subCall) cover() error {
	id := c.get("id")
	if t := c.x.tracks[id]; t != nil {
		id = cmp.Or(t.Cover, c.x.albumOf[t.ID].cover)
	} else if a := c.x.album[id]; a != nil {
		id = a.cover
	} else if p := c.x.artist[id]; p != nil {
		id, _ = c.artist(p)["coverArt"].(string)
	} else if p, err := c.findList(id); err == nil {
		id = ""
		for _, x := range p.Items {
			if t := c.x.tracks[x]; t != nil && t.Cover != "" {
				id = t.Cover
				break
			}
		}
	}
	if !hexName.MatchString(id) {
		return noData
	}
	name := filepath.Join(c.s.covers, id)
	if c.num("size", 0, 4000) > 0 {
		name = c.s.smallCover(name)
	}
	f, err := os.Open(name)
	if err != nil {
		return noData
	}
	defer f.Close()
	c.w.Header().Set("Cache-Control", "private, max-age=86400")
	http.ServeContent(c.w, c.r, "", time.Time{}, f)
	return nil
}
func (c *subCall) lyrics(t *Track) (string, error) {
	var text string
	err := c.s.db.QueryRow("SELECT lyrics FROM tracks WHERE id = ?", t.ID).Scan(&text)
	return text, err
}

var lineTime = regexp.MustCompile(`^\[(\d+):(\d+(?:\.\d+)?)\]`)

func linesOf(text string) (lines []obj, synced bool) {
	for _, l := range strings.Split(strings.ReplaceAll(text, "\r\n", "\n"), "\n") {
		if m := lineTime.FindStringSubmatch(l); m != nil {
			min, _ := strconv.Atoi(m[1])
			sec, _ := strconv.ParseFloat(m[2], 64)
			lines, synced = append(lines, obj{"start": int64(min)*60000 + int64(sec*1000+0.5), "value": strings.TrimSpace(l[len(m[0]):])}), true
		} else if !strings.HasPrefix(l, "[") {
			lines = append(lines, obj{"value": l})
		}
	}
	if synced {
		lines = slices.DeleteFunc(lines, func(o obj) bool { _, ok := o["start"]; return !ok })
	}
	return
}

// answer returns the name and the content of the only element inside the response; an empty name means "just ok".
func (c *subCall) answer(method string) (string, any, error) {
	switch method {
	case "ping", "scrobble", "setRating":
		return "", nil, nil
	case "getLicense":
		return "license", obj{"valid": true}, nil
	case "getOpenSubsonicExtensions":
		return "openSubsonicExtensions", []obj{{"name": "formPost", "versions": []int{1}}, {"name": "songLyrics", "versions": []int{1}}}, nil
	case "getMusicFolders":
		return "musicFolders", obj{"musicFolder": []obj{{"id": 1, "name": c.s.cfg.Name}}}, nil
	case "getUser":
		add := rank[c.d.Role] >= rank[Add]
		return "user", obj{"username": c.d.ID, "scrobblingEnabled": false, "adminRole": false, "settingsRole": false, "downloadRole": true, "uploadRole": false, "playlistRole": add, "coverArtRole": false, "commentRole": false, "podcastRole": false, "streamRole": true, "jukeboxRole": false, "shareRole": false, "folder": []int{1}}, nil
	case "getScanStatus", "startScan":
		if method == "startScan" && rank[c.d.Role] >= rank[Add] {
			select {
			case c.s.rescan <- struct{}{}:
			default:
			}
		}
		return "scanStatus", obj{"scanning": c.s.progress.Load() != nil, "count": len(c.x.order)}, nil
	case "getIndexes":
		return "indexes", obj{"lastModified": c.x.rev, "ignoredArticles": "", "index": c.indexes()}, nil
	case "getArtists":
		return "artists", obj{"ignoredArticles": "", "index": c.indexes()}, nil
	case "getArtist":
		p := c.x.artist[c.get("id")]
		if p == nil {
			return "", nil, noData
		}
		o := c.artist(p)
		o["album"] = c.albums(p.albums)
		return "artist", o, nil
	case "getAlbum":
		a := c.x.album[c.get("id")]
		if a == nil {
			return "", nil, noData
		}
		o := c.album(a)
		o["song"] = c.songs(a.tracks)
		return "album", o, nil
	case "getMusicDirectory":
		if a := c.x.album[c.get("id")]; a != nil {
			return "directory", obj{"id": a.id, "parent": a.artistID, "name": a.name, "child": c.songs(a.tracks)}, nil
		} else if p := c.x.artist[c.get("id")]; p != nil {
			return "directory", obj{"id": p.id, "name": p.name, "child": c.albums(p.albums)}, nil
		}
		return "", nil, noData
	case "getSong":
		if t := c.x.tracks[c.get("id")]; t != nil {
			return "song", c.song(t), nil
		}
		return "", nil, noData
	case "getAlbumList", "getAlbumList2":
		l, err := c.list()
		return strings.Replace(strings.TrimPrefix(method, "get"), "A", "a", 1), obj{"album": c.albums(l)}, err
	case "getRandomSongs", "getSongsByGenre":
		l := slices.Clone(c.x.order)
		if g := foldName(c.get("genre")); g != "" {
			l = slices.DeleteFunc(l, func(t *Track) bool {
				return !slices.ContainsFunc(genresOf(t), func(x string) bool { return foldName(x) == g })
			})
		}
		if method == "getSongsByGenre" {
			return "songsByGenre", obj{"song": c.songs(page(l, c.num("offset", 0, 1<<30), c.num("count", 10, 500)))}, nil
		}
		mrand.Shuffle(len(l), func(i, j int) { l[i], l[j] = l[j], l[i] })
		return "randomSongs", obj{"song": c.songs(page(l, 0, c.num("size", 10, 500)))}, nil
	case "getGenres":
		type count struct{ songs, albums int }
		by := map[string]*count{}
		for _, a := range c.x.albums {
			seen := map[string]bool{}
			for _, t := range a.tracks {
				for _, g := range genresOf(t) {
					if g == "" {
						continue
					}
					if by[g] == nil {
						by[g] = &count{}
					}
					by[g].songs++
					if !seen[g] {
						seen[g] = true
						by[g].albums++
					}
				}
			}
		}
		l := []obj{}
		for _, g := range slices.Sorted(maps.Keys(by)) {
			l = append(l, obj{"value": g, "songCount": by[g].songs, "albumCount": by[g].albums})
		}
		return "genres", obj{"genre": l}, nil
	case "search2", "search3":
		artists, albums, songs := c.search()
		return "searchResult" + method[6:], obj{"artist": c.artistList(artists), "album": c.albums(albums), "song": c.songs(songs)}, nil
	case "getStarred", "getStarred2":
		return "s" + method[4:], c.starred(), nil
	case "star", "unstar":
		return "", nil, c.setStars(method == "star")
	case "getPlaylists":
		l := []obj{}
		for _, p := range c.x.lists {
			l = append(l, c.playlist(p, false))
		}
		return "playlists", obj{"playlist": l}, nil
	case "getPlaylist":
		p, err := c.findList(c.get("id"))
		return "playlist", c.playlist(p, true), err
	case "createPlaylist":
		p := Playlist{ID: token(9), Name: c.get("name")}
		if id := c.get("playlistId"); id != "" {
			var err error
			if p, err = c.findList(id); err != nil {
				return "", nil, err
			}
			p.Name = cmp.Or(c.get("name"), p.Name)
		} else if p.Name == "" {
			return "", nil, subError{10, "Name is missing"}
		}
		p.Items = c.r.Form["songId"]
		o, err := c.keepList(p)
		return "playlist", o, err
	case "updatePlaylist":
		p, err := c.findList(c.get("playlistId"))
		if err != nil {
			return "", nil, err
		}
		drop := map[int]bool{}
		for _, v := range c.r.Form["songIndexToRemove"] {
			if n, err := strconv.Atoi(v); err == nil {
				drop[n] = true
			}
		}
		// They count only what they were shown.
		items, at := []string{}, 0
		for _, id := range p.Items {
			if c.x.tracks[id] != nil {
				if at++; drop[at-1] {
					continue
				}
				items = append(items, id)
			}
		}
		p.Name, p.Items = cmp.Or(c.get("name"), p.Name), append(items, c.r.Form["songIdToAdd"]...)
		_, err = c.keepList(p)
		return "", nil, err
	case "deletePlaylist":
		p, err := c.findList(c.get("id"))
		if err == nil && rank[c.d.Role] < rank[Add] {
			err = subError{50, "Not allowed"}
		}
		if err == nil {
			err = c.s.dropPlaylist(p.ID)
		}
		return "", nil, err
	case "getLyrics":
		for _, t := range c.x.order {
			if t.HasLyrics && foldName(t.Title) == foldName(c.get("title")) && strings.Contains(foldName(t.Artist), foldName(c.get("artist"))) {
				text, err := c.lyrics(t)
				lines, _ := linesOf(text)
				out := []string{}
				for _, l := range lines {
					out = append(out, l["value"].(string))
				}
				return "lyrics", obj{"artist": t.Artist, "title": t.Title, "value": strings.Join(out, "\n")}, err
			}
		}
		return "lyrics", obj{}, nil
	case "getLyricsBySongId":
		t := c.x.tracks[c.get("id")]
		if t == nil {
			return "", nil, noData
		}
		text, err := c.lyrics(t)
		if err != nil || text == "" {
			return "lyricsList", obj{}, err
		}
		lines, synced := linesOf(text)
		return "lyricsList", obj{"structuredLyrics": []obj{{"displayArtist": t.Artist, "displayTitle": t.Title, "lang": "xxx", "synced": synced, "line": lines}}}, nil
	case "getPodcasts", "getNewestPodcasts", "getInternetRadioStations", "getBookmarks", "getShares", "getNowPlaying", "getTopSongs", "getSimilarSongs", "getSimilarSongs2", "getVideos":
		return strings.ToLower(method[3:4]) + method[4:], obj{}, nil
	case "getArtistInfo", "getArtistInfo2", "getAlbumInfo", "getAlbumInfo2":
		return map[string]string{"getArtistInfo": "artistInfo", "getArtistInfo2": "artistInfo2"}[method] + map[bool]string{true: "albumInfo"}[strings.HasPrefix(method, "getAlbum")], obj{}, nil
	}
	return "", nil, subError{0, "Not supported"}
}

func (s *Server) subsonicRoutes() {
	// The password is shown once, to whoever asks: the player may do what its person may, except managing the server.
	s.on("POST /v1/players", Listen, func(w http.ResponseWriter, r *http.Request, d *Device) (any, error) {
		var b struct{ Name string }
		if err := read(r, &b); err != nil {
			return nil, err
		}
		role := d.Role
		if role == Owner {
			role = Add
			if err := s.remember(r); err != nil {
				return nil, err
			}
		}
		// Both are typed by hand on some other phone or a TV: no letters that look alike.
		const letters = "abcdefghjkmnpqrstuvwxyz23456789"
		word := func(n int) string {
			b := make([]byte, n)
			rand.Read(b)
			for i := range b {
				b[i] = letters[int(b[i])%len(letters)]
			}
			return string(b)
		}
		p := &Device{ID: "player-" + word(6), Name: cleanName(b.Name), key: []byte(word(16))}
		now := s.now().Unix()
		if _, err := s.db.Exec("INSERT INTO devices (id, name, kind, role, key, created, seen, person) VALUES (?, ?, 'player', ?, ?, ?, ?, ?)", p.ID, p.Name, role, p.key, now, now, d.Person); err != nil {
			return nil, err
		}
		return map[string]any{"user": p.ID, "password": string(p.key), "addresses": s.addresses()}, nil
	})
	s.mux.HandleFunc("/rest/{method}", s.subsonic)
}

func (s *Server) player(r *http.Request) (*Device, error) {
	wrong := subError{40, "Wrong username or password"}
	d, err := s.access.device(r.Form.Get("u"))
	if err == errDenied {
		return nil, wrong
	} else if err != nil {
		return nil, err
	}
	key := string(d.key)
	given, want := r.Form.Get("p"), key
	if v, ok := strings.CutPrefix(given, "enc:"); ok {
		b, _ := hex.DecodeString(v)
		given = string(b)
	} else if given == "" {
		given = strings.ToLower(r.Form.Get("t"))
		h := md5.Sum([]byte(key + r.Form.Get("s")))
		want = hex.EncodeToString(h[:])
	}
	if d.Kind != "player" || subtle.ConstantTimeCompare([]byte(given), []byte(want)) != 1 {
		return nil, wrong
	}
	if now := s.now().Unix(); now-d.Seen > 3600 {
		s.db.Exec("UPDATE devices SET seen = ? WHERE id = ?", now, d.ID)
	}
	return d, nil
}

func (s *Server) subsonic(w http.ResponseWriter, r *http.Request) {
	// Players that run in a browser live on another origin; nothing here depends on cookies.
	w.Header().Set("Access-Control-Allow-Origin", "*")
	r.Body = http.MaxBytesReader(w, r.Body, 1<<20)
	if r.ParseForm() != nil {
		http.Error(w, "bad request", 400)
		return
	}
	method := strings.TrimSuffix(r.PathValue("method"), ".view")
	c := &subCall{s: s, w: w, r: r}
	name, v, err := func() (string, any, error) {
		var err error
		// Asked before signing in, to learn how to.
		if method == "getOpenSubsonicExtensions" {
			return c.answer(method)
		}
		if c.d, err = s.player(r); err != nil {
			return "", nil, err
		}
		if c.x, err = s.catalogue(); err != nil {
			return "", nil, err
		}
		if c.stars, err = s.starsOf(c.d.Person); err != nil {
			return "", nil, err
		}
		switch method {
		case "stream":
			return "-", nil, c.stream(false)
		case "download":
			return "-", nil, c.stream(true)
		case "getCoverArt":
			return "-", nil, c.cover()
		}
		return c.answer(method)
	}()
	if err == nil && name == "-" {
		return
	}
	out := obj{"status": "ok", "version": subsonicVersion, "type": "ampwit", "serverVersion": Version, "openSubsonic": true}
	if err != nil {
		e, ok := err.(subError)
		if !ok {
			if f, isFailure := err.(failure); isFailure {
				e = subError{0, f.text}
			} else {
				if r.Context().Err() != nil {
					return
				}
				s.fail(w, err)
				return
			}
		}
		out["status"], out["error"] = "failed", obj{"code": e.code, "message": e.text}
	} else if name != "" {
		out[name] = v
	}
	w.Header().Set("Cache-Control", "no-store")
	if f := r.Form.Get("f"); f == "json" || f == "jsonp" {
		w.Header().Set("Content-Type", "application/json; charset=utf-8")
		json.NewEncoder(w).Encode(obj{"subsonic-response": out})
		return
	}
	w.Header().Set("Content-Type", "application/xml; charset=utf-8")
	out["xmlns"] = "http://subsonic.org/restapi"
	var b strings.Builder
	b.WriteString(xml.Header)
	element(&b, "subsonic-response", out)
	w.Write([]byte(b.String()))
}

func (s *Server) starsOf(person string) (map[string]int64, error) {
	rows, err := s.db.Query("SELECT id, at FROM stars WHERE person = ?", person)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	out := map[string]int64{}
	for rows.Next() {
		var id string
		var at int64
		if err = rows.Scan(&id, &at); err != nil {
			return nil, err
		}
		out[id] = at
	}
	return out, rows.Err()
}

// element writes the same object as XML: values are attributes, lists are repeated elements, "value" is the text.
func element(b *strings.Builder, name string, v any) {
	switch x := v.(type) {
	case obj:
		b.WriteString("<" + name)
		keys, text := slices.Sorted(maps.Keys(x)), ""
		for _, k := range keys {
			switch y := x[k].(type) {
			case obj, []obj, []int:
			default:
				if k == "value" {
					text = fmt.Sprint(y)
					continue
				}
				b.WriteString(" " + k + `="`)
				xml.EscapeText(b, []byte(fmt.Sprint(y)))
				b.WriteString(`"`)
			}
		}
		b.WriteString(">")
		xml.EscapeText(b, []byte(text))
		for _, k := range keys {
			switch x[k].(type) {
			case obj, []obj, []int:
				element(b, k, x[k])
			}
		}
		b.WriteString("</" + name + ">")
	case []obj:
		for _, y := range x {
			element(b, name, y)
		}
	case []int:
		for _, y := range x {
			fmt.Fprintf(b, "<%s>%d</%s>", name, y, name)
		}
	}
}

func (s *Server) dropPlaylist(id string) error {
	defer s.mirrorPlaylists()
	return change(s.db, func(tx *sql.Tx, rev int64) error {
		_, err := tx.Exec("UPDATE playlists SET gone = 1, items = '[]', updated = ?, rev = ? WHERE id = ? AND gone = 0", s.now().UnixMilli(), rev, id)
		return err
	})
}

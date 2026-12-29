package server

import (
	"encoding/json"
	"fmt"
	"log"
	"os"
	"path/filepath"
	"regexp"
	"slices"
	"strings"
)

const mirrorDir = "Playlists"

// mirrorPlaylists keeps .m3u8 copies in the music folder: the collection stays useful without us.
func (s *Server) mirrorPlaylists() {
	s.mirrorMu.Lock()
	defer s.mirrorMu.Unlock()
	if err := s.mirror(); err != nil {
		log.Printf("playlists: %v", err)
	}
}

func (s *Server) mirror() error {
	music := s.roots[0]
	l, err := s.library(0)
	if err != nil {
		return err
	}
	tracks := map[string]*Track{}
	for i := range l.Tracks {
		tracks[l.Tracks[i].ID] = &l.Tracks[i]
	}
	if err = music.fs.MkdirAll(mirrorDir, 0o755); err != nil {
		return err
	}
	// We only ever touch the files we wrote ourselves.
	var ours, now []string
	if v, err := getMeta(s.db, "mirror"); err != nil {
		return err
	} else if v != "" {
		json.Unmarshal([]byte(v), &ours)
	}
	texts := map[string]string{}
	for _, p := range l.Playlists {
		base, name := safeName(p.Name), ""
		for i := 1; name == ""; i++ {
			try := base + ".m3u8"
			if i > 1 {
				try = fmt.Sprintf("%s (%d).m3u8", base, i)
			}
			_, err := music.fs.Stat(filepath.Join(mirrorDir, try))
			if texts[strings.ToLower(try)] == "" && (err != nil || slices.Contains(ours, try)) {
				name = try
			}
		}
		var b strings.Builder
		b.WriteString("#EXTM3U\n#PLAYLIST:" + p.Name + "\n")
		for _, id := range p.Items {
			t := tracks[id]
			if t == nil {
				continue
			}
			label := t.Title
			if t.Artist != "" {
				label = t.Artist + " - " + t.Title
			}
			where := "../" + t.Path
			if r := s.root(t.Root); r != nil && r != music {
				where = filepath.ToSlash(filepath.Join(r.Dir, filepath.FromSlash(t.Path)))
			}
			fmt.Fprintf(&b, "#EXTINF:%d,%s\n%s\n", (t.DurationMs+500)/1000, strings.ReplaceAll(label, "\n", " "), where)
		}
		texts[strings.ToLower(name)] = name
		now = append(now, name)
		if err = music.fs.WriteFile(filepath.Join(mirrorDir, name), []byte(b.String()), 0o644); err != nil {
			return err
		}
	}
	for _, n := range ours {
		if !slices.Contains(now, n) {
			if err := music.fs.Remove(filepath.Join(mirrorDir, n)); err != nil && !os.IsNotExist(err) {
				return err
			}
		}
	}
	b, _ := json.Marshal(now)
	_, err = s.db.Exec("INSERT OR REPLACE INTO meta VALUES ('mirror', ?)", string(b))
	return err
}

var unsafeName = regexp.MustCompile(`[/\\:*?"<>|\x00-\x1f]+`)

func safeName(s string) string {
	s = strings.Trim(strings.Join(strings.Fields(unsafeName.ReplaceAllString(s, " ")), " "), ". ")
	for len(s) > 120 {
		r := []rune(s)
		s = string(r[:len(r)-1])
	}
	if s == "" {
		return "_"
	}
	return s
}

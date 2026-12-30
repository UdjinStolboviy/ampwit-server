package server

import (
	"errors"
	"net/http"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"time"

	"ampwit-server/internal/codecs"
)

const webLimit = 2 << 30

var webTypes = map[string]string{"mp3": "audio/mpeg", "flac": "audio/flac", "wav": "audio/wav", "ogg": "audio/ogg", "opus": "audio/ogg", "aac": "audio/mp4", "alac": "audio/mp4"}

func (s *Server) playRoutes() {
	// The browser says what it can play (?can=mp3,flac); everything else becomes FLAC once and is kept for a while.
	s.on("GET /v1/play/{id}", Listen, func(w http.ResponseWriter, r *http.Request, d *Device) (any, error) {
		t, err := s.track(r.PathValue("id"))
		if err != nil {
			return nil, err
		}
		if kind := webTypes[t.Format]; kind != "" && slices.Contains(strings.Split(r.URL.Query().Get("can"), ","), t.Format) {
			if t.Format == "aac" && strings.EqualFold(filepath.Ext(t.Path), ".aac") {
				kind = "audio/aac"
			}
			r.SetPathValue("sha", t.Sha256)
			w.Header().Set("Content-Type", kind)
			return s.file(w, r, d)
		}
		p, err := s.converted(r, t)
		if err != nil {
			return nil, err
		}
		f, err := os.Open(p)
		if err != nil {
			return nil, err
		}
		defer f.Close()
		h := w.Header()
		h.Set("Content-Type", "audio/flac")
		h.Set("ETag", `"`+t.Sha256+`-web"`)
		h.Set("Cache-Control", "private, max-age=86400")
		http.ServeContent(w, r, "", time.Time{}, f)
		return nil, nil
	})
	s.on("GET /v1/status", Listen, func(w http.ResponseWriter, r *http.Request, _ *Device) (any, error) {
		var n, size int64
		if err := s.db.QueryRow("SELECT COUNT(*), COALESCE(SUM(size), 0) FROM tracks WHERE gone = 0").Scan(&n, &size); err != nil {
			return nil, err
		}
		return map[string]any{"version": Version, "tracks": n, "size": size, "free": freeSpace(s.roots[0].Dir)}, nil
	})
}

func (s *Server) converted(r *http.Request, t *Track) (string, error) {
	to := filepath.Join(s.web, t.Sha256+".flac")
	s.webMu.Lock()
	defer s.webMu.Unlock()
	if touch(to) {
		return to, nil
	}
	root := s.root(t.Root)
	if root == nil {
		return "", missing
	}
	if err := s.codecs.Transcode(r.Context(), filepath.Join(root.Dir, filepath.FromSlash(t.Path)), 0, "flac", to); errors.Is(err, codecs.ErrUnsupported) {
		return "", failure{415, "cannot play this here"}
	} else if err != nil {
		return "", err
	}
	s.trimWeb(to)
	return to, nil
}

// trimWeb keeps the folder of converted files within its limit; `keep` was just made.
func (s *Server) trimWeb(keep string) {
	s.trimMu.Lock()
	defer s.trimMu.Unlock()
	// Oldest out first.
	list, _ := os.ReadDir(s.web)
	var all []os.FileInfo
	total := int64(0)
	for _, e := range list {
		if i, err := e.Info(); err == nil && !e.IsDir() {
			all = append(all, i)
			total += i.Size()
		}
	}
	slices.SortFunc(all, func(a, b os.FileInfo) int { return a.ModTime().Compare(b.ModTime()) })
	for _, i := range all {
		if total <= webLimit {
			break
		}
		if i.Name() != filepath.Base(keep) && os.Remove(filepath.Join(s.web, i.Name())) == nil {
			total -= i.Size()
		}
	}
}

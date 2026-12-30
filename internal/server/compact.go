package server

import (
	"context"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"io"
	"net/http"
	"os"
	"path/filepath"
	"time"

	"ampwit-server/internal/codecs"
)

// A compact copy is Opus at 160 kbit/s for phones short of space. It is made when first asked for and kept for a while
// next to what browsers play. The encoder always gives the same bytes, so a download survives the copy being made anew.

// Below this the original is about as small as its Opus copy.
const compactFrom = 320 // kbit/s

type compactJob struct {
	done chan struct{}
	err  error
}

func (s *Server) compactName(sha string) string { return filepath.Join(s.web, sha+".opus") }

func (s *Server) bySha(sha string) (*Track, error) {
	var id string
	if err := s.db.QueryRow("SELECT id FROM tracks WHERE sha256 = ? AND gone = 0 LIMIT 1", sha).Scan(&id); err != nil {
		return nil, missing
	}
	return s.track(id)
}

func (s *Server) compactRoutes() {
	// Encoding an album takes longer than a tunnel lets a request live: answer {"ready": false} and let the phone ask again.
	s.on("POST /v1/compact/{sha}", Listen, func(w http.ResponseWriter, r *http.Request, _ *Device) (any, error) {
		t, err := s.bySha(r.PathValue("sha"))
		if err != nil {
			return nil, err
		}
		if !t.compactable() {
			return nil, failure{415, "small already"}
		}
		j := s.compact(t)
		select {
		case <-j.done:
		case <-r.Context().Done():
			return nil, r.Context().Err()
		case <-time.After(s.compactWait):
			return map[string]any{"ready": false}, nil
		}
		s.forget(t.Sha256, j)
		if errors.Is(j.err, codecs.ErrUnsupported) {
			return nil, failure{415, "cannot read this here"}
		} else if j.err != nil {
			return nil, j.err
		}
		f, err := os.Open(s.compactName(t.Sha256))
		if err != nil {
			return nil, err
		}
		defer f.Close()
		h := sha256.New()
		n, err := io.Copy(h, f)
		if err != nil {
			return nil, err
		}
		return map[string]any{"ready": true, "sha256": hex.EncodeToString(h.Sum(nil)), "size": n}, nil
	})
	s.on("GET /v1/compact/{sha}", Listen, func(w http.ResponseWriter, r *http.Request, _ *Device) (any, error) {
		t, err := s.bySha(r.PathValue("sha"))
		if err != nil {
			return nil, err
		}
		f, err := os.Open(s.compactName(t.Sha256))
		if err != nil {
			return nil, missing
		}
		defer f.Close()
		w.Header().Set("Content-Type", "audio/ogg")
		w.Header().Set("ETag", `"`+t.Sha256+`-opus"`)
		w.Header().Set("Cache-Control", "private, max-age=86400")
		http.ServeContent(w, r, "", time.Time{}, f)
		return nil, nil
	})
}

func (t *Track) compactable() bool {
	return t.Lossless && t.DurationMs > 0 && t.Size*8/t.DurationMs > compactFrom
}

// forget drops a finished job once somebody has seen how it ended; the next one looks at the disk again.
func (s *Server) forget(sha string, j *compactJob) {
	s.compactMu.Lock()
	defer s.compactMu.Unlock()
	if s.compacts[sha] == j {
		delete(s.compacts, sha)
	}
}

// compact starts encoding or joins the one that is running. One at a time: the rest of the computer is not ours.
func (s *Server) compact(t *Track) *compactJob {
	s.compactMu.Lock()
	defer s.compactMu.Unlock()
	if j := s.compacts[t.Sha256]; j != nil {
		return j
	}
	j := &compactJob{done: make(chan struct{})}
	s.compacts[t.Sha256] = j
	s.compactJobs.Add(1)
	go func() {
		defer s.compactJobs.Done()
		defer close(j.done)
		select {
		case s.compactTurn <- struct{}{}:
			defer func() { <-s.compactTurn }()
		case <-s.life.Done():
			j.err = context.Canceled
			return
		}
		to := s.compactName(t.Sha256)
		if touch(to) {
			return
		}
		root := s.root(t.Root)
		if root == nil {
			j.err = missing
			return
		}
		if j.err = s.codecs.Transcode(s.life, filepath.Join(root.Dir, filepath.FromSlash(t.Path)), 0, "opus", to); j.err == nil {
			s.trimWeb(to)
		}
	}()
	return j
}

// touch tells whether the file is there and makes it the newest one.
func touch(name string) bool {
	now := time.Now()
	return os.Chtimes(name, now, now) == nil
}

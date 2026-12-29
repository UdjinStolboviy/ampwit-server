// Package codecs runs Ampwit's own audio codecs, compiled to WebAssembly, inside the server process.
// Every file is parsed in a sandbox: a broken or hostile file can at most fail its own request.
package codecs

import (
	"context"
	_ "embed"
	"encoding/binary"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"time"

	"github.com/tetratelabs/wazero"
	"github.com/tetratelabs/wazero/api"
	"github.com/tetratelabs/wazero/experimental"
	"github.com/tetratelabs/wazero/imports/wasi_snapshot_preview1"
)

//go:embed codecs.wasm
var binary_ []byte

// ErrUnsupported means the file is not audio we can read.
var ErrUnsupported = errors.New("unsupported audio")

type Info struct {
	Format     string
	Rate       int
	Channels   int
	Bits       int
	Kbps       int
	Lossless   bool
	DSD        bool
	Subsongs   int
	DurationMs int64
}

type Codecs struct {
	rt   wazero.Runtime
	mod  wazero.CompiledModule
	jobs chan struct{}
}

// New compiles the module. cache may be "" (then every start compiles again).
func New(ctx context.Context, cache string) (*Codecs, error) {
	cfg := wazero.NewRuntimeConfig().
		WithCoreFeatures(api.CoreFeaturesV2 | experimental.CoreFeaturesExceptionHandling).
		WithMemoryLimitPages(8192). // 512 MiB
		WithCloseOnContextDone(false)
	if cache != "" {
		c, err := wazero.NewCompilationCacheWithDir(cache)
		if err != nil {
			return nil, err
		}
		cfg = cfg.WithCompilationCache(c)
	}
	rt := wazero.NewRuntimeWithConfig(ctx, cfg)
	if _, err := wasi_snapshot_preview1.Instantiate(ctx, rt); err != nil {
		return nil, err
	}
	mod, err := rt.CompileModule(ctx, binary_)
	if err != nil {
		return nil, err
	}
	return &Codecs{rt: rt, mod: mod, jobs: make(chan struct{}, max(1, runtime.NumCPU()-1))}, nil
}

func (c *Codecs) Close() error { return c.rt.Close(context.Background()) }

// job is one sandbox with a single read-only file and, optionally, one writable directory.
type job struct {
	ctx  context.Context
	m    api.Module
	path uint32
	name uint32
}

func (c *Codecs) run(ctx context.Context, file, out string, limit time.Duration, f func(*job) error) error {
	select {
	case c.jobs <- struct{}{}:
	case <-ctx.Done():
		return ctx.Err()
	}
	defer func() { <-c.jobs }()
	ctx, stop := context.WithTimeout(ctx, limit)
	defer stop()
	abs, err := filepath.Abs(file)
	if err != nil {
		return err
	}
	fs := wazero.NewFSConfig().WithFSMount(one{abs}, "/in")
	if out != "" {
		fs = fs.WithDirMount(out, "/out")
	}
	m, err := c.rt.InstantiateModule(ctx, c.mod, wazero.NewModuleConfig().WithName("").WithFSConfig(fs).WithStartFunctions("_initialize"))
	if err != nil {
		return err
	}
	defer m.Close(context.Background())
	j := &job{ctx: ctx, m: m}
	j.path, err = j.text("/in/file")
	if err == nil {
		j.name, err = j.text(filepath.Base(file))
	}
	if err != nil {
		return err
	}
	return f(j)
}

func (j *job) call(name string, args ...uint64) (uint64, error) {
	r, err := j.m.ExportedFunction(name).Call(j.ctx, args...)
	if err != nil {
		return 0, fmt.Errorf("%s: %w", name, err)
	}
	if len(r) == 0 {
		return 0, nil
	}
	return r[0], nil
}
func (j *job) alloc(n int) (uint32, error) {
	p, err := j.call("malloc", uint64(n))
	if err == nil && uint32(p) == 0 {
		err = errors.New("codecs: out of memory")
	}
	return uint32(p), err
}
func (j *job) text(s string) (uint32, error) {
	s = strings.ReplaceAll(s, "\x00", "")
	p, err := j.alloc(len(s) + 1)
	if err == nil {
		j.m.Memory().Write(p, append([]byte(s), 0))
	}
	return p, err
}

// options mirrors AkOptions: name, dsd, subsong, soundfont.
func (j *job) options(subsong int) (uint32, error) {
	p, err := j.alloc(16)
	if err != nil {
		return 0, err
	}
	b := make([]byte, 16)
	binary.LittleEndian.PutUint32(b, j.name)
	binary.LittleEndian.PutUint32(b[8:], uint32(subsong))
	j.m.Memory().Write(p, b)
	return p, nil
}

// Probe reads the format without decoding the whole file.
func (c *Codecs) Probe(ctx context.Context, file string) (Info, error) {
	var out Info
	err := c.run(ctx, file, "", time.Minute, func(j *job) error {
		o, err := j.options(0)
		if err != nil {
			return err
		}
		src, err := j.call("ak_open", uint64(j.path), uint64(o), 0)
		if err != nil {
			return err
		}
		if uint32(src) == 0 {
			return ErrUnsupported
		}
		// AkInfo: format[16], 8 ints, subsongs, double (aligned to 8).
		p, err := j.alloc(64)
		if err != nil {
			return err
		}
		if _, err = j.call("ak_info", src, uint64(p)); err != nil {
			return err
		}
		b, _ := j.m.Memory().Read(p, 64)
		n := func(i int) int { return int(int32(binary.LittleEndian.Uint32(b[16+i*4:]))) }
		format, _, _ := strings.Cut(string(b[:16]), "\x00")
		d, _ := j.m.Memory().ReadFloat64Le(p + 48)
		out = Info{Format: format, Rate: n(0), Channels: n(1), Bits: n(2), Kbps: n(3), Lossless: n(4) != 0, DSD: n(5) != 0, Subsongs: n(7), DurationMs: int64(d*1000 + 0.5)}
		return nil
	})
	return out, err
}

// Tags returns the tags as Ampwit writes them: title, artist, year…; nil when there are none.
func (c *Codecs) Tags(ctx context.Context, file string) (map[string]any, error) {
	var out map[string]any
	err := c.run(ctx, file, "", time.Minute, func(j *job) error {
		p, err := j.call("ak_tags", uint64(j.path), uint64(j.name))
		if err != nil || uint32(p) == 0 {
			return err
		}
		return json.Unmarshal(j.string(uint32(p)), &out)
	})
	return out, err
}
func (j *job) string(p uint32) []byte {
	m := j.m.Memory()
	for end := p; end < m.Size(); end++ {
		if b, _ := m.ReadByte(end); b == 0 {
			s, _ := m.Read(p, end-p)
			return s
		}
	}
	return nil
}

// Cover writes the embedded picture to `to` and reports whether there was one.
func (c *Codecs) Cover(ctx context.Context, file, to string) (bool, error) {
	found := false
	err := c.into(to, func(dir string) error {
		return c.run(ctx, file, dir, time.Minute, func(j *job) error {
			out, err := j.text("/out/out")
			if err != nil {
				return err
			}
			r, err := j.call("ak_cover", uint64(j.path), uint64(j.name), uint64(out))
			found = int32(r) == 1
			return err
		})
	}, func() bool { return found })
	return found, err
}

// WriteTags changes `file` itself; the sandbox works on it inside its own directory, so give it a copy that is alone there.
// An empty value removes a field. cover: nil keeps the picture, empty removes it.
func (c *Codecs) WriteTags(ctx context.Context, file string, tags map[string]string, cover *[]byte) error {
	dir := filepath.Dir(file)
	var pairs []string
	for k, v := range tags {
		pairs = append(pairs, k, v)
	}
	if cover != nil && len(*cover) > 0 {
		p := filepath.Join(dir, ".cover")
		if err := os.WriteFile(p, *cover, 0o600); err != nil {
			return err
		}
		defer os.Remove(p)
	}
	return c.run(ctx, file, dir, 5*time.Minute, func(j *job) error {
		path, err := j.text("/out/" + filepath.Base(file))
		if err != nil {
			return err
		}
		list, err := j.alloc(4 * (len(pairs) + 1))
		if err != nil {
			return err
		}
		for i, s := range pairs {
			p, err := j.text(s)
			if err != nil {
				return err
			}
			j.m.Memory().WriteUint32Le(list+uint32(i)*4, p)
		}
		j.m.Memory().WriteUint32Le(list+uint32(len(pairs))*4, 0)
		var pic uint32
		if cover != nil {
			s := ""
			if len(*cover) > 0 {
				s = "/out/.cover"
			}
			if pic, err = j.text(s); err != nil {
				return err
			}
		}
		r, err := j.call("ak_tags_write", uint64(path), uint64(j.name), uint64(list), uint64(pic))
		if err == nil && int32(r) != 0 {
			err = ErrUnsupported
		}
		return err
	})
}

// Transcode converts any format to "flac" (24-bit) or "wav" for browsers. rate 0 keeps the original up to 96 kHz.
// AAC, AC-3 and E-AC-3 have no decoder here: phones and TVs play them themselves, browsers play AAC.
func (c *Codecs) Transcode(ctx context.Context, file string, rate int, format, to string) error {
	if i, err := c.Probe(ctx, file); err != nil {
		return err
	} else if i.Format == "aac" || i.Format == "ac3" || i.Format == "eac3" {
		return ErrUnsupported
	}
	good := false
	return c.into(to, func(dir string) error {
		return c.run(ctx, file, dir, 30*time.Minute, func(j *job) error {
			o, err := j.options(0)
			if err != nil {
				return err
			}
			out, err := j.text("/out/out")
			if err != nil {
				return err
			}
			f, err := j.text(format)
			if err != nil {
				return err
			}
			r, err := j.call("ak_transcode", uint64(j.path), uint64(o), 0, 0, uint64(uint32(rate)), uint64(out), uint64(f), 0, 0)
			if err == nil && int32(r) != 1 {
				err = ErrUnsupported
			}
			good = err == nil
			return err
		})
	}, func() bool { return good })
}

// into runs f with an empty directory next to `to` and moves its result into place in one step.
func (c *Codecs) into(to string, f func(dir string) error, good func() bool) error {
	dir, err := os.MkdirTemp(filepath.Dir(to), ".codecs-")
	if err != nil {
		return err
	}
	defer os.RemoveAll(dir)
	if err := f(dir); err != nil || !good() {
		return err
	}
	return os.Rename(filepath.Join(dir, "out"), to)
}

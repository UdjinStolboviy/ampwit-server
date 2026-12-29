package codecs

import (
	"io/fs"
	"os"
	"time"
)

// one is a file system that holds nothing but "file": the sandbox cannot see the rest of the library.
type one struct{ path string }

func (o one) Open(name string) (fs.File, error) {
	switch name {
	case ".":
		return root{}, nil
	case "file":
		return os.Open(o.path)
	}
	return nil, &fs.PathError{Op: "open", Path: name, Err: fs.ErrNotExist}
}

type root struct{}

func (root) Stat() (fs.FileInfo, error) { return root{}, nil }
func (root) Read([]byte) (int, error)   { return 0, fs.ErrInvalid }
func (root) Close() error               { return nil }
func (root) Name() string               { return "." }
func (root) Size() int64                { return 0 }
func (root) Mode() fs.FileMode          { return fs.ModeDir | 0o555 }
func (root) ModTime() time.Time         { return time.Time{} }
func (root) IsDir() bool                { return true }
func (root) Sys() any                   { return nil }

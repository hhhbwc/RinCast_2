package main

import (
	"os"
	"path/filepath"
	"strconv"
	"sync"
)

// rotateWriter appends log output to path and rotates it to path.1, path.2, ...
// once a write would push the active file past maxBytes. If writing or rotation
// fails (disk full, file locked), lines fall back to os.Stderr instead of being
// silently dropped. Safe for concurrent use by log.Output.
type rotateWriter struct {
	mu      sync.Mutex
	path    string
	maxByte int64
	keep    int
	f       *os.File
	size    int64
}

func newRotateWriter(path string, maxBytes int64, keep int) (*rotateWriter, error) {
	if maxBytes <= 0 {
		maxBytes = 16 << 20
	}
	if keep < 0 {
		keep = 0
	}
	if dir := filepath.Dir(path); dir != "." && dir != "" {
		if err := os.MkdirAll(dir, 0o750); err != nil {
			return nil, err
		}
	}
	f, err := os.OpenFile(path, os.O_CREATE|os.O_WRONLY|os.O_APPEND, 0o600)
	if err != nil {
		return nil, err
	}
	var size int64
	if st, err := f.Stat(); err == nil {
		size = st.Size()
	}
	// Tighten permissions on pre-existing files too (POSIX; Windows uses ACLs).
	_ = f.Chmod(0o600)
	return &rotateWriter{path: path, maxByte: maxBytes, keep: keep, f: f, size: size}, nil
}

func (w *rotateWriter) Write(p []byte) (int, error) {
	w.mu.Lock()
	defer w.mu.Unlock()
	if w.f != nil && w.size > 0 && w.size+int64(len(p)) > w.maxByte {
		w.rotateLocked()
	}
	if w.f != nil {
		n, err := w.f.Write(p)
		w.size += int64(n)
		if err == nil {
			return n, nil
		}
		// Keep the broken handle closed and retry on the next write via stderr.
		_ = w.f.Close()
		w.f = nil
	}
	// Fallback so shutdown/diagnostic lines are never lost.
	return os.Stderr.Write(p)
}

// rotateLocked shifts backups path.(keep-1) -> path.keep ... path -> path.1 and
// opens a fresh active file. Called with w.mu held.
func (w *rotateWriter) rotateLocked() {
	if w.f == nil {
		return
	}
	_ = w.f.Close()
	w.f = nil
	if w.keep == 0 {
		// No backups requested: truncate in place.
	} else {
		oldest := backupName(w.path, w.keep)
		_ = os.Remove(oldest) // best effort; Windows rename fails if target exists
		for i := w.keep - 1; i >= 1; i-- {
			src := backupName(w.path, i)
			dst := backupName(w.path, i+1)
			if _, err := os.Stat(src); err == nil {
				_ = os.Rename(src, dst)
			}
		}
		_ = os.Rename(w.path, backupName(w.path, 1))
	}
	f, err := os.OpenFile(w.path, os.O_CREATE|os.O_WRONLY|os.O_TRUNC, 0o600)
	if err != nil {
		w.size = 0
		return
	}
	w.f = f
	w.size = 0
}

func backupName(path string, i int) string {
	return path + "." + strconv.Itoa(i)
}

func (w *rotateWriter) close() error {
	w.mu.Lock()
	defer w.mu.Unlock()
	if w.f == nil {
		return nil
	}
	err := w.f.Close()
	w.f = nil
	return err
}

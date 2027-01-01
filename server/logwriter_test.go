package main

import (
	"fmt"
	"log"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"sync"
	"testing"
)

func TestRotateWriterConcurrentNoLoss(t *testing.T) {
	dir := t.TempDir()
	path := filepath.Join(dir, "svc.log")
	rw, err := newRotateWriter(path, 2048, 200)
	if err != nil {
		t.Fatalf("newRotateWriter: %v", err)
	}
	t.Cleanup(func() {
		log.SetOutput(os.Stderr)
		_ = rw.close()
	})

	log.SetOutput(rw)
	const workers = 8
	const perWorker = 150
	var wg sync.WaitGroup
	for g := 0; g < workers; g++ {
		wg.Add(1)
		go func(id int) {
			defer wg.Done()
			for i := 0; i < perWorker; i++ {
				log.Printf("marker worker=%d seq=%d padding=%s", id, i, strings.Repeat("x", 20))
			}
		}(g)
	}
	wg.Wait()
	if err := rw.close(); err != nil {
		t.Fatalf("close: %v", err)
	}

	// Concatenate every rotated backup plus the active file and verify all 1200
	// unique markers survived rotation exactly once.
	seen := map[string]int{}
	files, err := filepath.Glob(path + "*")
	if err != nil || len(files) < 3 {
		t.Fatalf("expected rotated files, got %v (err=%v)", files, err)
	}
	for _, f := range files {
		data, err := os.ReadFile(f)
		if err != nil {
			t.Fatalf("read %s: %v", f, err)
		}
		for _, line := range strings.Split(strings.TrimSpace(string(data)), "\n") {
			idx := strings.Index(line, "marker ")
			if idx >= 0 {
				seen[line[idx:]]++
			}
		}
	}
	if len(seen) != workers*perWorker {
		t.Fatalf("distinct markers = %d, want %d", len(seen), workers*perWorker)
	}
	for w := 0; w < workers; w++ {
		for i := 0; i < perWorker; i++ {
			key := fmt.Sprintf("marker worker=%d seq=%d padding=%s", w, i, strings.Repeat("x", 20))
			if seen[key] != 1 {
				t.Fatalf("marker %q seen %d times, want 1", key, seen[key])
			}
		}
	}
}

func TestRotateWriterBackupCountBoundedAndMode(t *testing.T) {
	dir := t.TempDir()
	path := filepath.Join(dir, "bounded.log")
	rw, err := newRotateWriter(path, 256, 3)
	if err != nil {
		t.Fatalf("newRotateWriter: %v", err)
	}
	defer rw.close()
	for i := 0; i < 40; i++ {
		if _, err := rw.Write([]byte("0123456789012345678901234567890123456789012345678901234567890123\n")); err != nil {
			t.Fatalf("write %d: %v", i, err)
		}
	}
	files, _ := filepath.Glob(path + "*")
	if len(files) > 4 { // active + 3 backups
		t.Fatalf("kept %d files, want at most 4", len(files))
	}
	st, err := os.Stat(path)
	if err != nil {
		t.Fatalf("stat active: %v", err)
	}
	if runtime.GOOS != "windows" && st.Mode().Perm()&0o077 != 0 {
		t.Fatalf("log file mode %o is more permissive than 0600", st.Mode().Perm())
	}
}

func TestRotateWriterPrunesExistingBackupsWhenKeepZero(t *testing.T) {
	dir := t.TempDir()
	path := filepath.Join(dir, "nokeep.log")
	rw, err := newRotateWriter(path, 128, 0)
	if err != nil {
		t.Fatalf("newRotateWriter: %v", err)
	}
	defer rw.close()
	for i := 0; i < 10; i++ {
		_, _ = rw.Write([]byte("0123456789012345678901234567890123456789012345678901234567890123\n"))
	}
	files, _ := filepath.Glob(path + "*")
	if len(files) != 1 {
		t.Fatalf("keep=0 left %d files (%v), want only the active file", len(files), files)
	}
}

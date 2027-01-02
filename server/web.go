package main

import (
	"embed"
	"io/fs"
	"net/http"
	"strings"
)

//go:embed web
var webFS embed.FS

// webHandler serves the landing page at / and the single-page account site. Unknown paths
// fall back to index.html so client-side routes (/link, /account) work on reload.
func webHandler() http.Handler {
	sub, _ := fs.Sub(webFS, "web")
	files := http.FileServer(http.FS(sub))
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		path := strings.TrimPrefix(r.URL.Path, "/")
		// r33 P3: only serve regular files. http.FileServer happily renders a
		// directory listing for an embedded subdirectory, so a directory path must
		// fall through to the SPA/landing page instead.
		if path != "" {
			if info, err := fs.Stat(sub, path); err == nil && !info.IsDir() {
				files.ServeHTTP(w, r)
				return
			}
		}
		page := "index.html"
		if path == "" {
			page = "landing.html"
		} else if legalPages[path] && hasLegalPage(path) {
			page = "legal/" + path + ".html"
		}
		data, _ := fs.ReadFile(sub, page)
		w.Header().Set("Content-Type", "text/html; charset=utf-8")
		w.Header().Set("Cache-Control", "no-cache")
		_, _ = w.Write(data)
	})
}

// The operator's own legal pages, if this build has them: web/legal/privacy.html, terms.html
// and imprint.html, served at /privacy, /terms and /imprint. They aren't part of the
// repository; whoever runs a server adds their own before building.
var legalPages = map[string]bool{"privacy": true, "terms": true, "imprint": true}

func hasLegalPage(name string) bool {
	_, err := fs.Stat(webFS, "web/legal/"+name+".html")
	return err == nil
}

// orLegalPage is the link to use for a legal page: the one configured, else the built-in page.
func orLegalPage(configured, name string) string {
	if configured != "" || !hasLegalPage(name) {
		return configured
	}
	return "/" + name
}

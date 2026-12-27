// fetch-upstream unpacks a GitHub repository and its submodules, pinned by commit in
// upstream.lock, into build/src using archive tarballs (no git).
//
//	go run ./cmd/fetch-upstream -dir ../grblhal/firmware [-clean]
//	go run ./cmd/fetch-upstream -dir ../grblhal/firmware -resolve dresco/STM32H7xx@<commit>
//
// -resolve rewrites upstream.lock by walking .gitmodules through the GitHub API
// (GITHUB_TOKEN raises the rate limit). A short SHA, branch or tag is pinned as its full SHA.
package main

import (
	"archive/tar"
	"bufio"
	"compress/gzip"
	"encoding/base64"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"net/http"
	"net/url"
	"os"
	"path"
	"path/filepath"
	"regexp"
	"strings"
)

type submodule struct {
	Path string `json:"path"`
	Repo string `json:"repo"`
	SHA  string `json:"sha"`
}

type lockfile struct {
	Repo       string      `json:"repo"`
	SHA        string      `json:"sha"`
	Submodules []submodule `json:"submodules"`
}

var repoURL = regexp.MustCompile(`^https?://github\.com/([^/]+/[^/]+?)(?:\.git)?/?$`)

func main() {
	dir := flag.String("dir", ".", "directory holding upstream.lock and build/")
	clean := flag.Bool("clean", false, "delete build/src before unpacking")
	resolve := flag.String("resolve", "", "OWNER/REPO@COMMIT: rewrite upstream.lock from GitHub and exit")
	flag.Parse()

	lockPath := filepath.Join(*dir, "upstream.lock")
	cache := filepath.Join(*dir, "build", "cache")
	src := filepath.Join(*dir, "build", "src")
	stamp := filepath.Join(src, ".stronghold-fetched")

	if *resolve != "" {
		repo, ref, ok := strings.Cut(*resolve, "@")
		if !ok {
			fail("-resolve wants OWNER/REPO@COMMIT")
		}
		sha, err := resolveCommit(repo, ref)
		if err != nil {
			fail(err.Error())
		}
		fmt.Printf("resolving submodules of %s@%s\n", repo, sha)
		subs, err := walkSubmodules(repo, sha, "")
		if err != nil {
			fail(err.Error())
		}
		out, _ := json.MarshalIndent(lockfile{Repo: repo, SHA: sha, Submodules: subs}, "", "  ")
		if err := os.WriteFile(lockPath, append(out, '\n'), 0o644); err != nil {
			fail(err.Error())
		}
		fmt.Printf("wrote %s (%d submodules)\n", lockPath, len(subs))
		return
	}

	var lock lockfile
	raw, err := os.ReadFile(lockPath)
	if err != nil {
		fail(err.Error())
	}
	if err := json.Unmarshal(raw, &lock); err != nil {
		fail("upstream.lock: " + err.Error())
	}
	want := lock.Repo + "@" + lock.SHA

	if *clean {
		os.RemoveAll(src)
	}
	if have, err := os.ReadFile(stamp); err == nil && strings.TrimSpace(string(have)) == want {
		fmt.Printf("build/src already holds %s\n", want)
		return
	}
	os.RemoveAll(src)

	fmt.Printf("root %s\n", want)
	if err := unpack(cache, lock.Repo, lock.SHA, src); err != nil {
		fail(err.Error())
	}
	for _, sm := range lock.Submodules {
		fmt.Printf("submodule %s <- %s@%.12s\n", sm.Path, sm.Repo, sm.SHA)
		if err := unpack(cache, sm.Repo, sm.SHA, filepath.Join(src, filepath.FromSlash(sm.Path))); err != nil {
			fail(err.Error())
		}
	}
	if err := os.WriteFile(stamp, []byte(want+"\n"), 0o644); err != nil {
		fail(err.Error())
	}
}

func fail(msg string) {
	fmt.Fprintln(os.Stderr, "fetch-upstream:", msg)
	os.Exit(1)
}

func apiGet(url string, v any) error {
	req, _ := http.NewRequest("GET", url, nil)
	req.Header.Set("Accept", "application/vnd.github+json")
	req.Header.Set("User-Agent", "stronghold-build")
	if tok := os.Getenv("GITHUB_TOKEN"); tok != "" {
		req.Header.Set("Authorization", "Bearer "+tok)
	}
	resp, err := http.DefaultClient.Do(req)
	if err != nil {
		return err
	}
	defer resp.Body.Close()
	if resp.StatusCode == http.StatusNotFound {
		return os.ErrNotExist
	}
	if resp.StatusCode != http.StatusOK {
		return fmt.Errorf("%s: HTTP %s", url, resp.Status)
	}
	return json.NewDecoder(resp.Body).Decode(v)
}

// resolveCommit returns the full SHA of a commit, branch or tag. walkSubmodules cannot tell
// an unknown commit from a repository without submodules, so check here first.
func resolveCommit(repo, ref string) (string, error) {
	var commit struct {
		SHA string `json:"sha"`
	}
	if err := apiGet(fmt.Sprintf("https://api.github.com/repos/%s/commits/%s", repo, url.PathEscape(ref)), &commit); err != nil {
		return "", fmt.Errorf("cannot find commit %q in %s: %w", ref, repo, err)
	}
	return commit.SHA, nil
}

func walkSubmodules(repo, sha, prefix string) ([]submodule, error) {
	var gm struct {
		Content string `json:"content"`
	}
	err := apiGet(fmt.Sprintf("https://api.github.com/repos/%s/contents/.gitmodules?ref=%s", repo, sha), &gm)
	if errors.Is(err, os.ErrNotExist) {
		return nil, nil
	}
	if err != nil {
		return nil, err
	}
	text, err := base64.StdEncoding.DecodeString(strings.ReplaceAll(gm.Content, "\n", ""))
	if err != nil {
		return nil, err
	}

	var out []submodule
	for _, m := range parseGitmodules(string(text)) {
		var info struct {
			Type string `json:"type"`
			SHA  string `json:"sha"`
		}
		if err := apiGet(fmt.Sprintf("https://api.github.com/repos/%s/contents/%s?ref=%s", repo, m.path, sha), &info); err != nil {
			return nil, err
		}
		if info.Type != "submodule" {
			return nil, fmt.Errorf("%s:%s is not a submodule at %s", repo, m.path, sha)
		}
		match := repoURL.FindStringSubmatch(strings.TrimSpace(m.url))
		if match == nil {
			return nil, fmt.Errorf("unsupported submodule url %q", m.url)
		}
		full := path.Join(prefix, m.path)
		fmt.Printf("  %-32s %s@%.12s\n", full, match[1], info.SHA)
		out = append(out, submodule{Path: full, Repo: match[1], SHA: info.SHA})
		nested, err := walkSubmodules(match[1], info.SHA, full)
		if err != nil {
			return nil, err
		}
		out = append(out, nested...)
	}
	return out, nil
}

type gitmodule struct{ path, url string }

func parseGitmodules(text string) []gitmodule {
	var mods []gitmodule
	var cur *gitmodule
	sc := bufio.NewScanner(strings.NewReader(text))
	for sc.Scan() {
		line := strings.TrimSpace(sc.Text())
		switch {
		case strings.HasPrefix(line, "[submodule"):
			mods = append(mods, gitmodule{})
			cur = &mods[len(mods)-1]
		case cur != nil && strings.Contains(line, "="):
			k, v, _ := strings.Cut(line, "=")
			switch strings.TrimSpace(k) {
			case "path":
				cur.path = strings.TrimSpace(v)
			case "url":
				cur.url = strings.TrimSpace(v)
			}
		}
	}
	var out []gitmodule
	for _, m := range mods {
		if m.path != "" && m.url != "" {
			out = append(out, m)
		}
	}
	return out
}

func fetchTarball(cache, repo, sha string) (string, error) {
	if err := os.MkdirAll(cache, 0o755); err != nil {
		return "", err
	}
	name := filepath.Join(cache, strings.ReplaceAll(repo, "/", "__")+"-"+sha+".tar.gz")
	if _, err := os.Stat(name); err == nil {
		return name, nil
	}
	url := fmt.Sprintf("https://github.com/%s/archive/%s.tar.gz", repo, sha)
	fmt.Printf("  download %s\n", url)
	resp, err := http.Get(url)
	if err != nil {
		return "", err
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		return "", fmt.Errorf("%s: HTTP %s", url, resp.Status)
	}
	part, err := os.Create(name + ".part")
	if err != nil {
		return "", err
	}
	if _, err := io.Copy(part, resp.Body); err != nil {
		part.Close()
		return "", err
	}
	part.Close()
	return name, os.Rename(name+".part", name)
}

// unpack extracts repo@sha into dest, dropping the archive's top-level directory.
func unpack(cache, repo, sha, dest string) error {
	tarPath, err := fetchTarball(cache, repo, sha)
	if err != nil {
		return err
	}
	f, err := os.Open(tarPath)
	if err != nil {
		return err
	}
	defer f.Close()
	gz, err := gzip.NewReader(f)
	if err != nil {
		return err
	}
	defer gz.Close()

	if err := os.MkdirAll(dest, 0o755); err != nil {
		return err
	}
	tr := tar.NewReader(gz)
	for {
		hdr, err := tr.Next()
		if err == io.EOF {
			return nil
		}
		if err != nil {
			return err
		}
		_, rel, ok := strings.Cut(hdr.Name, "/")
		if !ok || rel == "" {
			continue
		}
		rel = path.Clean(rel)
		if rel == "." || strings.HasPrefix(rel, "../") {
			return fmt.Errorf("%s: refusing path %q", tarPath, hdr.Name)
		}
		target := filepath.Join(dest, filepath.FromSlash(rel))
		switch hdr.Typeflag {
		case tar.TypeDir:
			if err := os.MkdirAll(target, 0o755); err != nil {
				return err
			}
		case tar.TypeReg:
			if err := os.MkdirAll(filepath.Dir(target), 0o755); err != nil {
				return err
			}
			mode := os.FileMode(hdr.Mode) & 0o777
			if mode == 0 {
				mode = 0o644
			}
			out, err := os.OpenFile(target, os.O_CREATE|os.O_WRONLY|os.O_TRUNC, mode)
			if err != nil {
				return err
			}
			if _, err := io.Copy(out, tr); err != nil {
				out.Close()
				return err
			}
			out.Close()
		case tar.TypeSymlink:
			os.Remove(target)
			if err := os.Symlink(hdr.Linkname, target); err != nil {
				return err
			}
		}
	}
}

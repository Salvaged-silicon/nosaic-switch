// Package pkgbuild turns a recipe into a .nos package.
//
// The flow is the same for every package, which is the point: there are no
// per-package build scripts, only data. Fetch a pinned source, verify it,
// apply a patch series, build it against the target's toolchain into a staging
// directory, and pack what landed there.
//
// Everything here runs inside the builder container, so the toolchain path and
// the repository root are the container's, not the host's.
package pkgbuild

import (
	"crypto/sha256"
	"encoding/hex"
	"fmt"
	"io"
	"net/http"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"time"

	"github.com/salvaged-silicon/nosaic-switch/internal/arch"
	"github.com/salvaged-silicon/nosaic-switch/internal/nospkg"
	"github.com/salvaged-silicon/nosaic-switch/internal/recipe"
)

// Options controls one package build.
type Options struct {
	Root   string // repository root
	Recipe *recipe.Recipe
	Arch   *arch.Arch

	// Epoch is SOURCE_DATE_EPOCH. Zero means "derive from the recipe", which
	// keeps a build reproducible without requiring the caller to remember.
	Epoch int64

	// Jobs is the parallelism passed to make.
	Jobs int

	OutDir string
	Log    io.Writer
}

// Result describes what was produced.
type Result struct {
	Path     string
	Manifest *nospkg.Manifest
}

// Build runs the whole flow and writes a .nos package.
func Build(o Options) (*Result, error) {
	if o.Log == nil {
		o.Log = io.Discard
	}
	if o.Jobs <= 0 {
		o.Jobs = 1
	}
	r := o.Recipe
	if errs := r.Validate(); len(errs) > 0 {
		return nil, fmt.Errorf("recipe is invalid: %s", strings.Join(errs, "; "))
	}

	// A package with no architecture-specific content is tagged "any" so one
	// build serves every board rather than being rebuilt per CPU.
	pkgArch := nospkg.ArchAny
	if r.Build != nil && r.Build.System != "none" {
		pkgArch = o.Arch.ID
	}

	epoch := o.Epoch
	if epoch == 0 {
		epoch = defaultEpoch
	}

	// Scoped by architecture, and it has to be.
	//
	// This was .cache/pkg/<name>, shared by every architecture. Two builds of
	// the same package then share one source tree and one stage directory:
	// build for x86_64 while a powerpc build is running and the second one
	// extracts over the first's patched tree, which surfaces as
	// "Reversed (or previously applied) patch detected" -- a message that
	// blames the patch rather than the sharing. Even run serially, a stage
	// directory left by another architecture is the wrong contents to install
	// from.
	//
	// Latent until now because CI gives each architecture its own container,
	// so nothing in CI ever shared these.
	work := filepath.Join(o.Root, ".cache", "pkg", r.Name, o.Arch.ID)
	if err := os.RemoveAll(work); err != nil {
		return nil, err
	}
	stage := filepath.Join(work, "stage")
	if err := os.MkdirAll(stage, 0o755); err != nil {
		return nil, err
	}

	var srcDir string
	switch {
	case r.Source != nil && r.Source.Local != "":
		// Copied into the work tree rather than built in place, so a build
		// cannot leave objects in the repository and two architectures cannot
		// collide in the same directory.
		from := filepath.Join(o.Root, r.Source.Local)
		if _, err := os.Stat(from); err != nil {
			return nil, fmt.Errorf("source.local %q is not in this repository: %w",
				r.Source.Local, err)
		}
		srcDir = filepath.Join(work, filepath.Base(r.Source.Local))
		if _, err := copyTree(from, srcDir); err != nil {
			return nil, fmt.Errorf("copying %s: %w", r.Source.Local, err)
		}
		fmt.Fprintf(o.Log, "==> building %s from this repository\n", r.Source.Local)

	case r.Source != nil:
		tarball, err := fetch(o, r)
		if err != nil {
			return nil, err
		}
		if srcDir, err = extract(o, tarball, work); err != nil {
			return nil, err
		}
		if err := applyPatches(o, srcDir); err != nil {
			return nil, err
		}
	}

	if _, err := stageDependencies(o); err != nil {
		return nil, err
	}

	if r.Build != nil && r.Build.System != "" && r.Build.System != "none" {
		// Two systems package what something else already built rather than
		// compiling from a tarball: sysroot-libc takes the C library out of
		// the toolchain, and kernel-headers takes the build tree out of the
		// kernel recipe's output. Neither has a source of its own.
		// no source of its own.
		if srcDir == "" && r.Build.System != "sysroot-libc" && r.Build.System != "kernel-headers" {
			return nil, fmt.Errorf("build.system is %q but the recipe has no source", r.Build.System)
		}
		if err := runBuild(o, srcDir, stage); err != nil {
			return nil, err
		}
	}

	entries, err := collect(o, stage)
	if err != nil {
		return nil, err
	}

	svcEntries, err := generateServices(o, work)
	if err != nil {
		return nil, err
	}
	entries = append(entries, svcEntries...)

	// Checked before packaging, so a contaminated build never becomes a file
	// somebody could install.
	if err := verifyELF(o.Arch, entries, hostToolPaths(r.Build.System)); err != nil {
		return nil, err
	}

	if len(entries) == 0 {
		return nil, fmt.Errorf("%s: the build produced no files — check build.system and install:", r.Name)
	}

	// A recipe loaded from a file records what it was; one built in memory
	// has no directory to hash, and its package is checked by file time.
	var recipeSum string
	if r.Path != "" {
		if recipeSum, err = recipe.Digest(filepath.Dir(r.Path)); err != nil {
			return nil, fmt.Errorf("%s: hashing the recipe: %w", r.Name, err)
		}
	}

	m := &nospkg.Manifest{
		Name:               r.Name,
		Version:            r.Version,
		Summary:            r.Summary,
		Arch:               pkgArch,
		Type:               nospkg.TypeComponent,
		License:            r.License,
		Redistributable:    r.Redistributable != nil && *r.Redistributable,
		RuntimeInstallable: r.RuntimeInstallable,
		Provides:           r.Provides,
		Conflicts:          r.Conflicts,
		Depends:            r.Depends,
		Build: nospkg.BuildInfo{
			Epoch:  epoch,
			Triple: o.Arch.Triple,
			Recipe: recipeSum,
		},
	}
	for _, u := range r.Users {
		m.Users = append(m.Users, nospkg.User{
			Name: u.Name, UID: u.UID, GID: u.GID,
			Home: u.Home, Shell: u.Shell,
		})
	}
	for _, s := range r.Services {
		m.Services = append(m.Services, nospkg.Service{
			Name: s.Name, Exec: s.Exec, After: s.After,
			Wants: s.Wants, Restart: s.Restart,
		})
	}

	if err := os.MkdirAll(o.OutDir, 0o755); err != nil {
		return nil, err
	}
	out := filepath.Join(o.OutDir, m.Filename())
	f, err := os.Create(out)
	if err != nil {
		return nil, err
	}
	if err := nospkg.Build(f, m, entries); err != nil {
		f.Close()
		return nil, err
	}
	if err := f.Close(); err != nil {
		return nil, err
	}
	fmt.Fprintf(o.Log, "==> %s (%d files)\n", out, len(m.Files))
	return &Result{Path: out, Manifest: m}, nil
}

// defaultEpoch is a fixed timestamp used when none is supplied. It is
// deliberately not the current time: a package built twice must be identical,
// and "now" is the one input guaranteed to differ.
const defaultEpoch = 1000000000 // 2001-09-09T01:46:40Z

// describe summarises a file that failed its checksum, so the next occurrence
// is diagnosable rather than merely reported.
func describe(path string) string {
	fi, err := os.Stat(path)
	if err != nil {
		return "unreadable: " + err.Error()
	}
	f, err := os.Open(path)
	if err != nil {
		return fmt.Sprintf("%d bytes, unreadable", fi.Size())
	}
	defer f.Close()
	head := make([]byte, 96)
	n, _ := f.Read(head)
	head = head[:n]

	kind := "unrecognised"
	switch {
	case n >= 2 && head[0] == 0x1f && head[1] == 0x8b:
		kind = "gzip (so probably truncated rather than wrong)"
	case n >= 6 && string(head[:6]) == "\xfd7zXZ\x00":
		kind = "xz"
	case n >= 1 && (head[0] == '<' || head[0] == '{'):
		kind = "text: an error page or a redirect served with a 200"
	}

	printable := true
	for _, b := range head {
		if b < 9 || (b > 13 && b < 32) {
			printable = false
			break
		}
	}
	if printable && n > 0 {
		return fmt.Sprintf("%d bytes, %s, starts %q", fi.Size(), kind, string(head))
	}
	return fmt.Sprintf("%d bytes, %s", fi.Size(), kind)
}

func fetch(o Options, r *recipe.Recipe) (string, error) {
	dl := filepath.Join(o.Root, "dl")
	if err := os.MkdirAll(dl, 0o755); err != nil {
		return "", err
	}
	name := filepath.Base(r.Source.URL)
	path := filepath.Join(dl, name)

	if _, err := os.Stat(path); os.IsNotExist(err) {
		urls := append([]string{r.Source.URL}, r.Source.Mirrors...)

		// Retry hard only when there is nowhere else to go. Where a mirror
		// exists, failing over quickly beats persisting against a host that is
		// refusing us -- busybox.net failed three CI runs in a row from
		// GitHub's address ranges while working fine elsewhere, and four
		// retries against it wasted a minute before reaching a mirror that
		// would have worked at once.
		attempts := 4
		if len(urls) > 1 {
			attempts = 2
		}

		var lastErr error
		for _, u := range urls {
			fmt.Fprintf(o.Log, "==> fetching %s\n", u)
			if err := downloadWithRetry(o, u, path, attempts); err != nil {
				fmt.Fprintf(o.Log, "    %v\n", err)
				lastErr = err
				continue
			}

			// Check the hash here, not after the loop. A host that answers
			// with the wrong bytes is exactly what the mirror list is for, and
			// checking afterwards meant a successful download of bad content
			// ended the build with mirrors left untried. CI failed that way
			// intermittently on zlib while the same URL served correct content
			// from elsewhere.
			//
			// The bad file is removed rather than left: it is indistinguishable
			// from a good one by name, and the next build would find it
			// cached and fail without even trying to fetch.
			sum, err := sha256File(path)
			if err != nil {
				lastErr = err
				continue
			}
			if sum != r.Source.SHA256 {
				// Say what arrived, not just that it was wrong. A hash tells
				// you nothing about the cause; a size and the first bytes
				// separate a truncated download from an error page from a
				// genuinely changed upstream, and this failed twice in CI with
				// no way to tell which.
				fmt.Fprintf(o.Log, "    checksum mismatch: %s\n", describe(path))
				fmt.Fprintf(o.Log, "    discarding and trying the next source\n")
				_ = os.Remove(path)
				lastErr = fmt.Errorf("%s from %s: checksum mismatch\n  expected %s\n  got      %s",
					name, u, r.Source.SHA256, sum)
				continue
			}

			lastErr = nil
			break
		}
		if lastErr != nil {
			return "", fmt.Errorf("could not fetch %s from any source: %w", name, lastErr)
		}
	}

	// Verified on every build, not only after downloading: a cached file can
	// be corrupted, or replaced.
	sum, err := sha256File(path)
	if err != nil {
		return "", err
	}
	if sum != r.Source.SHA256 {
		return "", fmt.Errorf("%s: checksum mismatch\n  expected %s\n  got      %s",
			name, r.Source.SHA256, sum)
	}
	return path, nil
}

// downloadWithRetry fetches a URL, resuming rather than restarting.
//
// A transfer of a hundred-megabyte kernel tarball fails often enough on an
// ordinary connection that treating one interruption as fatal makes builds
// flaky for reasons that have nothing to do with the code. Resuming also means
// a retry costs only what was lost, not the whole file again.
func downloadWithRetry(o Options, url, dst string, attempts int) error {
	var err error
	for i := range attempts {
		if i > 0 {
			// Linear backoff: the failures worth retrying here are transient
			// resets and closed connections, not rate limits.
			time.Sleep(time.Duration(i*2) * time.Second)
			fmt.Fprintf(o.Log, "    retrying (%d of %d)\n", i+1, attempts)
		}
		err = downloadResume(url, dst+".part")
		if err == nil {
			return os.Rename(dst+".part", dst)
		}
	}
	return err
}

func downloadResume(url, tmp string) error {
	var have int64
	if fi, statErr := os.Stat(tmp); statErr == nil {
		have = fi.Size()
	}

	req, err := http.NewRequest(http.MethodGet, url, nil)
	if err != nil {
		return err
	}
	if have > 0 {
		req.Header.Set("Range", fmt.Sprintf("bytes=%d-", have))
	}

	resp, err := http.DefaultClient.Do(req)
	if err != nil {
		return err
	}
	defer resp.Body.Close()

	switch resp.StatusCode {
	case http.StatusOK:
		// The server ignored the range, so start again.
		have = 0
	case http.StatusPartialContent:
	case http.StatusRequestedRangeNotSatisfiable:
		// Already complete as far as the server is concerned.
		return nil
	default:
		return fmt.Errorf("%s: %s", url, resp.Status)
	}

	flags := os.O_CREATE | os.O_WRONLY
	if have > 0 {
		flags |= os.O_APPEND
	} else {
		flags |= os.O_TRUNC
	}
	f, err := os.OpenFile(tmp, flags, 0o644)
	if err != nil {
		return err
	}
	if _, err := io.Copy(f, resp.Body); err != nil {
		f.Close()
		return err
	}
	return f.Close()
}

func sha256File(path string) (string, error) {
	f, err := os.Open(path)
	if err != nil {
		return "", err
	}
	defer f.Close()
	h := sha256.New()
	if _, err := io.Copy(h, f); err != nil {
		return "", err
	}
	return hex.EncodeToString(h.Sum(nil)), nil
}

func extract(o Options, tarball, work string) (string, error) {
	src := filepath.Join(work, "src")
	if err := os.MkdirAll(src, 0o755); err != nil {
		return "", err
	}
	fmt.Fprintf(o.Log, "==> extracting %s\n", filepath.Base(tarball))
	// --no-same-owner: release tarballs carry the packager's uid, which means
	// nothing on either side of a container boundary.
	args := []string{"--no-same-owner", "-xf", tarball, "-C", src}
	if ex := o.Recipe.Source.Extract; len(ex) > 0 {
		// "*" stops at a slash, so "*/sdk" is the top directory's sdk and
		// nothing deeper; a directory that matches brings its contents.
		args = append(args, "--wildcards", "--no-wildcards-match-slash")
		for _, d := range ex {
			args = append(args, "*/"+strings.Trim(d, "/"))
		}
	}
	cmd := exec.Command("tar", args...)
	if out, err := cmd.CombinedOutput(); err != nil {
		return "", fmt.Errorf("extracting %s: %v\n%s", tarball, err, out)
	}
	ents, err := os.ReadDir(src)
	if err != nil {
		return "", err
	}
	if len(ents) == 1 && ents[0].IsDir() {
		return filepath.Join(src, ents[0].Name()), nil
	}
	return src, nil
}

func applyPatches(o Options, srcDir string) error {
	r := o.Recipe
	if len(r.Patches) == 0 {
		return nil
	}
	dir := filepath.Dir(r.Path)
	for _, p := range r.Patches {
		full := filepath.Join(dir, p)
		fmt.Fprintf(o.Log, "==> applying %s\n", p)
		f, err := os.Open(full)
		if err != nil {
			return fmt.Errorf("patch %s: %w", p, err)
		}
		cmd := exec.Command("patch", "-p1", "--batch", "--forward")
		cmd.Dir = srcDir
		cmd.Stdin = f
		out, err := cmd.CombinedOutput()
		f.Close()
		if err != nil {
			return fmt.Errorf("applying %s: %v\n%s", p, err, out)
		}
	}
	return nil
}

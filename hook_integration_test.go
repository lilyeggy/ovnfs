//go:build hooktest && (linux || darwin)

package main

import (
	"bufio"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strconv"
	"strings"
	"syscall"
	"testing"
	"time"

	"github.com/stencil-hq/ovnfs/api"
)

// The helper keeps a directory cache warm between parent actions. Its second
// mode loops with an open virtual FD, so killing it tests EOF teardown rather
// than the library's graceful destructor.
const integrationObserver = `#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
int main(int argc, char **argv) {
  if(argc != 2) return 2;
  if(strcmp(argv[1], "route") == 0) {
    unsigned char buf[65536];
    int fd = open("route-seed", O_RDONLY);
    if(fd < 0) return 20;
    for(int pass=0; pass<3; ++pass) {
      if(pread(fd, buf, sizeof(buf), 0) != sizeof(buf)) return 21;
      for(size_t i=0; i<sizeof(buf); ++i) if(buf[i] != 'A') return 22;
      puts("captured"); fflush(stdout);
      if(pass<2 && getchar() == EOF) return 23;
    }
    return close(fd) != 0;
  }
  if(strcmp(argv[1], "write-local") == 0) {
    int fd = open("local/immutable", O_WRONLY | O_TRUNC);
    return fd < 0 || write(fd, "new", 3) != 3 || close(fd);
  }
  if(strcmp(argv[1], "immutable-route") == 0) {
    int fd = open("local/immutable", O_RDONLY);
    if(fd < 0) return 30;
    char a[4], b[8] = {0};
    struct iovec dst[] = {{NULL, 0}, {a, sizeof a}, {b, sizeof b}};
    // A native read across EOF touches only the reported prefix.
    if(preadv(fd, dst, 3, 65529) != 7 || memcmp(a,"9abc",4) ||
       memcmp(b,"def",3) || b[3] != 0 || lseek(fd,0,SEEK_CUR) != 0) return 31;
    if(readv(fd,dst,3) != 12 || memcmp(a,"0123",4) || memcmp(b,"456789ab",8)) return 32;
    void *bad = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if(bad == MAP_FAILED) return 33;
    errno = 0;
    if(read(fd,bad,1) != -1 || errno != EFAULT || munmap(bad,4096) ||
       lseek(fd,0,SEEK_CUR) != 12 || read(fd,a,1) != 1 || a[0] != 'c') return 34;
    puts("immutable"); fflush(stdout);
    if(getchar() == EOF || pread(fd,a,4,0) != 3 || memcmp(a,"new",3)) return 35;
    return close(fd) != 0;
  }
  if(strcmp(argv[1], "collide") == 0) {
    // Same primary epoch bucket as lane/route-seed, different Bloom block.
    int fd = open("bump-48975", O_WRONLY | O_CREAT | O_EXCL, 0600);
    if(fd < 0 || write(fd, "b", 1) != 1 || close(fd) || unlink("bump-48975")) return 24;
    return 0;
  }
  if(strcmp(argv[1], "burst") == 0) {
    char buf[65536] = {1}; int fd = open("burst", O_CREAT | O_RDWR, 0600);
    if(fd < 0 || pwrite(fd,buf,sizeof buf,0) != sizeof buf) return 3;
    puts("ready"); fflush(stdout);
    for (unsigned i=0;;i++) { size_t n=i%2 ? 4096 : sizeof buf; if(pwrite(fd,buf,n,0)!=(ssize_t)n) return 4; }
  }
  char path[512], data[256];
  while(fgets(path, sizeof path, stdin)) {
    path[strcspn(path,"\n")]=0;
    int listed=0; DIR *dir=opendir("."); if(!dir) return 5;
    struct dirent *de; while((de=readdir(dir))) if(!strcmp(de->d_name,path)) listed=1;
    if(closedir(dir)) return 6;
    struct stat st; if(stat(path,&st)) {if(errno!=ENOENT||listed) return 7; puts("missing");}
    else { if(!listed)return 8; int fd=open(path,O_RDONLY); if(fd<0) return 9;
      ssize_t n=read(fd,data,sizeof(data)-1); if(n<0||close(fd))return 10; data[n]=0;
      printf("%o:%s\n",(unsigned)(st.st_mode&0777),data);
    }
    fflush(stdout);
  }
  return ferror(stdin)!=0;
}`

func hookTestExec(t *testing.T, dir string, args ...string) []byte {
	t.Helper()
	ctx, cancel := context.WithTimeout(t.Context(), 45*time.Second)
	defer cancel()
	cmd := exec.CommandContext(ctx, args[0], args[1:]...)
	cmd.Dir = dir
	cmd.WaitDelay = time.Second
	b, err := cmd.CombinedOutput()
	if err != nil {
		t.Fatalf("%q in %s: %v\n%s", args, dir, err, b)
	}
	return b
}

func hookTestWrite(t *testing.T, path, data string) {
	t.Helper()
	if err := os.WriteFile(path, []byte(data), 0644); err != nil {
		t.Fatal(err)
	}
	if err := os.Chmod(path, 0644); err != nil {
		t.Fatal(err)
	}
}

func TestHookLiveExport(t *testing.T) {
	bin := os.Getenv("OVNFS_HOOK_BIN")
	if bin == "" {
		var err error
		bin, err = filepath.Abs("bin/ovnfs")
		if err != nil {
			t.Fatal(err)
		}
	}
	probes := os.Getenv("OVNFS_HOOK_PROBES")
	if probes == "" {
		var err error
		probes, err = filepath.Abs("hook/build")
		if err != nil {
			t.Fatal(err)
		}
	}
	// Take the CLI and C tools from the build under test, never a daemon in HOME.
	for _, path := range []string{bin, filepath.Join(probes, "io_probe")} {
		if _, err := os.Stat(path); err != nil {
			t.Fatalf("make test-hook needs %s: %v", path, err)
		}
	}
	t.Setenv("HOME", t.TempDir())
	t.Setenv("GIT_CONFIG_GLOBAL", os.DevNull)
	t.Setenv("GIT_CONFIG_NOSYSTEM", "1")
	t.Setenv("GIT_AUTHOR_NAME", "hook-test")
	t.Setenv("GIT_COMMITTER_NAME", "hook-test")
	t.Setenv("GIT_AUTHOR_EMAIL", "test@localhost")
	t.Setenv("GIT_COMMITTER_EMAIL", "test@localhost")
	t.Setenv("GOTOOLCHAIN", "local")
	t.Setenv("GOWORK", "off")
	t.Setenv("GOPROXY", "off")
	fixtures := t.TempDir()
	helper := filepath.Join(fixtures, "observer")
	hookTestWrite(t, helper+".c", integrationObserver)
	hookTestExec(t, fixtures, append(hookTestCC(), "-o", helper, helper+".c")...)
	for _, proto := range []string{"hook", defaultProto()} {
		t.Run(proto, func(t *testing.T) {
			// Keep the entire socket path under the sockaddr_un length limit.
			root, err := os.MkdirTemp("/tmp", "ov-hook-")
			if err != nil {
				t.Fatal(err)
			}
			defer os.RemoveAll(root)
			state, mount, src := filepath.Join(root, "s"), filepath.Join(root, "m"), filepath.Join(root, "repo")
			if err = os.Mkdir(src, 0700); err != nil {
				t.Fatal(err)
			}
			for name, data := range map[string]string{"seed": "source", "pull-file": "before", "prog.c": "#include <stdio.h>\nint main(void){FILE *f=fopen(\"seed\",\"r\"); return !(f && fgetc(f)=='s' && !fclose(f));}\n", "go.mod": "module example.test/hook\n\ngo 1.24\n", "cmd/tool/main.go": "package main\nfunc main(){}\n"} {
				p := filepath.Join(src, name)
				if err = os.MkdirAll(filepath.Dir(p), 0755); err != nil {
					t.Fatal(err)
				}
				hookTestWrite(t, p, data)
			}
			hookTestWrite(t, filepath.Join(src, ".gitignore"), "local/\n")
			if err := os.Mkdir(filepath.Join(src, "local"), 0755); err != nil {
				t.Fatal(err)
			}
			hookTestWrite(t, filepath.Join(src, "local", "immutable"), strings.Repeat("0123456789abcdef", 4096))
			hookTestWrite(t, filepath.Join(src, "route-seed"), strings.Repeat("A", 65536))
			hookTestWrite(t, filepath.Join(src, "route-alias"), strings.Repeat("B", 65536))
			hookTestWrite(t, filepath.Join(src, "route-prefix"), strings.Repeat("P", (2<<20)+64))
			hookTestExec(t, src, "git", "init", "-q")
			hookTestExec(t, src, "git", "add", ".")
			hookTestExec(t, src, "git", "commit", "-qm", "base")
			flags := []string{"--state", state, "--mount", mount}
			cliRun := func(t *testing.T, args ...string) []byte {
				t.Helper()
				return hookTestExec(t, src, append(append([]string{bin}, flags...), args...)...)
			}
			logPath := filepath.Join(root, "daemon.log")
			log, err := os.Create(logPath)
			if err != nil {
				t.Fatal(err)
			}
			defer log.Close()
			serveArgs := append(append([]string{}, flags...), "serve", "--proto", proto, "--local", "frozen", "--no-guard", "--hook-server", "--idle-exit", "0")
			if proto == "hook" {
				serveArgs = append(serveArgs, "--nfs-xattrs")
			}
			srv := exec.Command(bin, serveArgs...)
			srv.Stdout, srv.Stderr = log, log
			if err = srv.Start(); err != nil {
				t.Fatal(err)
			}
			done := make(chan struct{})
			go func() { _ = srv.Wait(); close(done) }()
			defer func() {
				_ = srv.Process.Signal(syscall.SIGTERM)
				select {
				case <-done:
				case <-time.After(5 * time.Second):
					_ = srv.Process.Kill()
					<-done
				}
				if t.Failed() {
					b, _ := os.ReadFile(logPath)
					t.Logf("daemon log:\n%s", b)
				}
			}()
			ctx, cancel := context.WithTimeout(t.Context(), 20*time.Second)
			defer cancel()
			early := make(chan error, 1)
			go func() { <-done; early <- errors.New("daemon exited") }()
			conn, err := awaitDaemon(ctx, state, early)
			if err != nil {
				t.Fatal(err)
			}
			defer conn.Close()
			w := conn.Welcome()
			lib, err := resolveHook(w, "")
			if err != nil {
				t.Fatal(err)
			}
			cliRun(t, "new", "--name", "lane", src)
			if runtime.GOOS == "darwin" {
				marker := filepath.Join(root, "unhooked-child-ran")
				args := append(append([]string{}, flags...), "hook", "--checkout", "lane", "--", "/bin/sh", "-c", `: > "$1"`, "sh", marker)
				out, err := exec.CommandContext(t.Context(), bin, args...).CombinedOutput()
				if err == nil || !strings.Contains(string(out), "protected executable") {
					t.Fatalf("protected tool was not refused: %v: %s", err, out)
				}
				if _, err := os.Stat(marker); !errors.Is(err, os.ErrNotExist) {
					t.Fatalf("protected child ran: stat(marker) = %v", err)
				}
			}
			co := filepath.Join(w.Mount, "lane")
			// A host symlink to a checkout must reach the SHM export even when
			// no kernel mount exists. A prefix-only path classifier loses it.
			alias := filepath.Join(root, "alias")
			if err := os.Symlink(co, alias); err != nil {
				t.Fatal(err)
			}
			child := func(args ...string) []byte {
				t.Helper()
				return cliRun(t, append([]string{"hook", "--checkout", "lane", "--"}, args...)...)
			}
			t.Run("read-route", func(t *testing.T) {
				runHookRouteCheck(t, bin, flags, src, helper)
			})
			t.Run("immutable-route", func(t *testing.T) {
				lane := "frozen-route"
				cliRun(t, "new", "--name", lane, "--rule", "local dir & local", src)
				defer cliRun(t, "rm", "--force", lane)
				beforeOpen, beforeRead := hookRouteCalls(t, bin, flags, src)
				r, in, lines := startRouteReader(t, bin, flags, src, lane, helper, "immutable-route")
				if got := hookTestLine(t, lines); got != "immutable" {
					t.Fatalf("immutable reader: %q", got)
				}
				opened, read := hookRouteCalls(t, bin, flags, src)
				if opened <= beforeOpen || read != beforeRead {
					t.Fatalf("native scalar and vector reads: OPEN delta %d, READ delta %d", opened-beforeOpen, read-beforeRead)
				}
				cliRun(t, "hook", "--checkout", lane, "--", helper, "write-local")
				cliRun(t, "snap", lane)
				if _, err := fmt.Fprintln(in); err != nil {
					t.Fatal(err)
				}
				if err := r.Wait(); err != nil {
					t.Fatalf("reading rebound OFD after freeze: %v", err)
				}
				if _, n := hookRouteCalls(t, bin, flags, src); n <= read {
					t.Fatal("frozen donor stayed authorized after checkout generation changed")
				}
			})
			t.Run("cancel-route", func(t *testing.T) {
				cliRun(t, "hook", "--checkout", "lane", "--", filepath.Join(probes, "io_probe"),
					"cancel-route", filepath.Join(co, "route-alias"), filepath.Join(src, "route-alias"))
			})
			t.Run("read-route-replacement", func(t *testing.T) {
				cliRun(t, "new", "--name", "route-edge", src)
				defer cliRun(t, "rm", "--force", "route-edge")
				donor := filepath.Join(src, "route-alias")
				defer hookTestWrite(t, donor, strings.Repeat("B", 65536))
				cliRun(t, "hook", "--checkout", "route-edge", "--", filepath.Join(probes, "io_probe"),
					"read-route", filepath.Join(w.Mount, "route-edge", "route-alias"), donor)
				prefix := filepath.Join(src, "route-prefix")
				defer hookTestWrite(t, prefix, strings.Repeat("P", (2<<20)+64))
				cliRun(t, "hook", "--checkout", "route-edge", "--", filepath.Join(probes, "io_probe"),
					"guarded-prefix", filepath.Join(w.Mount, "route-edge", "route-prefix"), prefix)
			})
			for _, suite := range []string{"posix-io", "stdio", "dirs", "metadata", "cwd", "mmap", "fork-exec-shell"} {
				t.Run(suite, func(t *testing.T) {
					hookTestExec(t, src, append(append([]string{bin}, flags...), "hook", "--checkout", "lane", "--", filepath.Join(probes, "io_probe"), suite, co)...)
				})
			}
			if t.Failed() {
				return
			}
			if runtime.GOOS == "linux" && proto == "hook" {
				t.Run("reject-go-pie", func(t *testing.T) {
					pie := os.Getenv("OVNFS_HOOK_TEST_GO_PIE")
					if pie == "" {
						pie = filepath.Join(fixtures, "go-pie")
						hookTestExec(t, src, "go", "build", "-buildmode=pie", "-o", pie, "./cmd/tool")
					}
					if _, err := eligibleHookExecutable(pie); err == nil || !strings.Contains(err.Error(), "uses raw filesystem syscalls") {
						t.Fatalf("Go PIE preflight: %v", err)
					}
					got := hookTestExec(t, src, append(append([]string{bin}, flags...), "hook", "--checkout", "lane", "--", filepath.Join(probes, "io_probe"), "--child-reject-exec", pie)...)
					if string(got) != "rejected\n" {
						t.Fatalf("nested Go PIE was not rejected by all exec paths: %q", got)
					}
				})
			}
			// Exercise original, loader-compatible programs, not copies of
			// protected system tools. Darwin's GNU tools use a "g" prefix.
			tool := func(names ...string) string {
				t.Helper()
				for _, name := range names {
					p, err := exec.LookPath(name)
					if err != nil {
						continue
					}
					p, err = filepath.EvalSymlinks(p)
					if err != nil {
						continue
					}
					if _, err := eligibleHookExecutable(p); err == nil {
						return p
					}
				}
				t.Fatalf("hook integration needs a preload-compatible %s", strings.Join(names, " or "))
				return ""
			}
			ls, cp, rm := tool("ls", "gls"), tool("cp", "gcp"), tool("rm", "grm")
			if b := child(ls, "-la"); !strings.Contains(string(b), "pull-file") {
				t.Fatalf("ls did not see checkout: %s", b)
			}
			walker := tool("find", "gfind", "fd")
			args := []string{walker, ".", "-name", "seed"}
			if filepath.Base(walker) == "fd" {
				args = []string{walker, "^seed$", "."}
			}
			if b := child(args...); !strings.Contains(string(b), "seed") {
				t.Fatalf("walker did not find seed: %s", b)
			}
			child(cp, filepath.Join(alias, "seed"), "tool-copy")
			child(rm, "tool-copy")
			compiler := []string{"cc"}
			if runtime.GOOS == "darwin" {
				cc := strings.TrimSpace(string(hookTestExec(t, src, "xcrun", "--find", "clang")))
				ld := strings.TrimSpace(string(hookTestExec(t, src, "xcrun", "--find", "ld")))
				sdk := strings.TrimSpace(string(hookTestExec(t, src, "xcrun", "--show-sdk-path")))
				compiler = []string{tool(cc), "-isysroot", sdk, "-fuse-ld=" + tool(ld)}
			}
			child(append(compiler, "prog.c", "-o", "local-prog")...)
			child("./local-prog")
			if runtime.GOOS == "darwin" {
				child("go", "build", "-o", "go-tool", "./cmd/tool")
			} else if proto != "hook" {
				hookTestExec(t, co, "go", "build", "-o", "go-tool", "./cmd/tool")
			}
			// land takes commits only and refuses uncommitted files beside them.
			child(rm, "-f", "local-prog", "go-tool")
			child("git", "status", "--porcelain")
			child(cp, "seed", "committed")
			child("git", "add", "committed")
			child("git", "commit", "-qm", "hook commit")
			cliRun(t, "land", "lane")
			if b, err := os.ReadFile(filepath.Join(src, "committed")); err != nil || string(b) != "source" {
				t.Fatalf("landed content = %q,%v", b, err)
			}
			makeHelper := func(mode string) *exec.Cmd {
				ctx := t.Context()
				cmd, err := prepareHookedCommand(hookLaunchSpec{Welcome: w, Lib: lib, Dir: co, Checkout: "lane", Args: []string{helper, mode}, Context: ctx})
				if err != nil {
					t.Fatal(err)
				}
				cmd.Stderr = os.Stderr
				return cmd
			}
			watch := makeHelper("watch")
			input, err := watch.StdinPipe()
			if err != nil {
				t.Fatal(err)
			}
			output, err := watch.StdoutPipe()
			if err != nil {
				t.Fatal(err)
			}
			if err = watch.Start(); err != nil {
				t.Fatal(err)
			}
			defer func() {
				_ = input.Close()
				_ = watch.Process.Kill()
				if watch.ProcessState == nil {
					_ = watch.Wait()
				}
			}()
			reader := bufio.NewReader(output)
			observe := func(name, want string) {
				t.Helper()
				if _, err := fmt.Fprintln(input, name); err != nil {
					t.Fatal(err)
				}
				got := hookTestLine(t, reader)
				if got != want {
					t.Fatalf("observer %s = %q, want %q", name, got, want)
				}
			}
			observe("pull-file", "644:before")
			hookTestWrite(t, filepath.Join(src, "pull-file"), "after")
			cliRun(t, "pull", "lane")
			observe("pull-file", "644:after")
			if proto != "hook" {
				observe("cross", "missing")
				p := filepath.Join(co, "cross")
				hookTestWrite(t, p, "kernel")
				if err = os.Chmod(p, 0600); err != nil {
					t.Fatal(err)
				}
				observe("cross", "600:kernel")
				child(cp, "seed", "from-hook")
				if b, err := os.ReadFile(filepath.Join(co, "from-hook")); err != nil || string(b) != "source" {
					t.Fatalf("mount read after hook write = %q,%v", b, err)
				}
				child(rm, "from-hook")
				if _, err := os.Stat(filepath.Join(co, "from-hook")); !os.IsNotExist(err) {
					t.Fatalf("mount after hook unlink: %v", err)
				}
				if err = os.Remove(p); err != nil {
					t.Fatal(err)
				}
				observe("cross", "missing")
			}
			if err = input.Close(); err != nil {
				t.Fatal(err)
			}
			if err = watch.Wait(); err != nil {
				t.Fatal(err)
			}
			status := func() api.Status {
				t.Helper()
				ctx, cancel := context.WithTimeout(t.Context(), time.Second)
				defer cancel()
				raw, err := conn.Call(ctx, "status", struct{}{})
				if err != nil {
					t.Fatal(err)
				}
				var st api.Status
				if err = json.Unmarshal(raw, &st); err != nil {
					t.Fatal(err)
				}
				return st
			}
			baselineFDs := hookTestFDs(t, srv.Process.Pid)
			burst := makeHelper("burst")
			out, err := burst.StdoutPipe()
			if err != nil {
				t.Fatal(err)
			}
			if err = burst.Start(); err != nil {
				t.Fatal(err)
			}
			defer func() {
				if burst.ProcessState == nil {
					_ = burst.Process.Kill()
					_ = burst.Wait()
				}
			}()
			if got := hookTestLine(t, bufio.NewReader(out)); got != "ready" {
				t.Fatalf("writer not ready: %q", got)
			}
			if st := status(); st.HookSessions == 0 || st.HookOFDs == 0 {
				t.Fatalf("writer not attached: %+v", st)
			}
			if err = burst.Process.Kill(); err != nil {
				t.Fatal(err)
			}
			_ = burst.Wait()
			deadline := time.Now().Add(time.Second)
			for {
				st := status()
				if st.HookSessions == 0 && st.HookOFDs == 0 {
					break
				}
				if time.Now().After(deadline) {
					t.Fatalf("leaked sessions=%d OFDs=%d after SIGKILL", st.HookSessions, st.HookOFDs)
				}
				time.Sleep(10 * time.Millisecond)
			}
			if got := hookTestFDs(t, srv.Process.Pid); got > baselineFDs {
				t.Fatalf("daemon leaked descriptors after SIGKILL: %d before, %d after", baselineFDs, got)
			}
			child(cp, "seed", "after-crash")
			cliRun(t, "rm", "--force", "lane")
		})
	}
}

func hookRouteCalls(t *testing.T, bin string, flags []string, src string) (opens, reads int64) {
	t.Helper()
	var st api.StatsReply
	args := append(append([]string{bin}, flags...), "--json", "stats")
	if err := json.Unmarshal(hookTestExec(t, src, args...), &st); err != nil {
		t.Fatal(err)
	}
	for _, timer := range st.Timers {
		if timer.Group == "shm" {
			switch timer.Name {
			case "OPEN":
				opens += timer.Count
			case "READ":
				reads += timer.Count
			}
		}
	}
	return
}

func startRouteReader(t *testing.T, bin string, flags []string, src, lane, reader, mode string) (*exec.Cmd, io.WriteCloser, *bufio.Reader) {
	t.Helper()
	args := append(append([]string{}, flags...), "hook", "--checkout", lane, "--", reader, mode)
	ctx, cancel := context.WithTimeout(t.Context(), 15*time.Second)
	t.Cleanup(cancel)
	cmd := exec.CommandContext(ctx, bin, args...)
	cmd.Dir, cmd.Stderr = src, os.Stderr
	in, err := cmd.StdinPipe()
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { _ = in.Close() })
	out, err := cmd.StdoutPipe()
	if err != nil {
		t.Fatal(err)
	}
	if err := cmd.Start(); err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() {
		if cmd.ProcessState == nil {
			in.Close()
			_ = cmd.Process.Kill()
			_ = cmd.Wait()
		}
	})
	return cmd, in, bufio.NewReader(out)
}

// runHookRouteCheck tests routing against actual data-plane calls, not timing.
// A changed donor must no longer serve the open checkout file, even at EOF.
func runHookRouteCheck(t *testing.T, bin string, flags []string, src, reader string) {
	t.Helper()
	calls := func() (int64, int64) { return hookRouteCalls(t, bin, flags, src) }
	beforeOpen, beforeRead := calls()
	cmd, in, lines := startRouteReader(t, bin, flags, src, "lane", reader, "route")
	if got := hookTestLine(t, lines); got != "captured" {
		t.Fatalf("first read: %q", got)
	}
	afterOpen, afterRead := calls()
	if afterOpen <= beforeOpen {
		t.Fatal("reader did not open through the hook")
	}
	if afterRead != beforeRead {
		t.Fatalf("unchanged donor required %d daemon READs", afterRead-beforeRead)
	}
	writer := append(append([]string{bin}, flags...), "hook", "--checkout", "lane", "--", reader, "collide")
	hookTestExec(t, src, writer...)
	if _, err := fmt.Fprintln(in); err != nil {
		t.Fatal(err)
	}
	if got := hookTestLine(t, lines); got != "captured" {
		t.Fatalf("after unrelated write: %q", got)
	}
	if _, n := calls(); n != afterRead {
		t.Fatalf("an unrelated colliding path cost %d daemon READs", n-afterRead)
	}
	donor := filepath.Join(src, "route-seed")
	if err := os.Truncate(donor, 1); err != nil {
		t.Fatal(err)
	}
	// The larger captured file must survive a truncate in the original repository.
	defer hookTestWrite(t, donor, strings.Repeat("A", 65536))
	if _, err := fmt.Fprintln(in); err != nil {
		t.Fatal(err)
	}
	if got := hookTestLine(t, lines); got != "captured" {
		t.Fatalf("after truncate: %q", got)
	}
	if err := cmd.Wait(); err != nil {
		t.Fatal(err)
	}
	if _, n := calls(); n <= afterRead {
		t.Fatal("damaged donor did not return to the daemon-held file")
	}
}

// hookTestCC is the compiler command line. The test replaces HOME, and a
// linker wrapper on PATH may resolve its real linker below HOME, so macOS
// links with the system one.
func hookTestCC() []string {
	if runtime.GOOS == "darwin" {
		return []string{"cc", "-fuse-ld=/usr/bin/ld"}
	}
	return []string{"cc"}
}

// hookTestFDs counts descriptors only, excluding cwd, libraries and mappings.
func hookTestFDs(t *testing.T, pid int) int {
	t.Helper()
	if runtime.GOOS == "linux" {
		fds, err := os.ReadDir(fmt.Sprintf("/proc/%d/fd", pid))
		if err != nil {
			t.Fatal(err)
		}
		return len(fds)
	}
	b := hookTestExec(t, "", "lsof", "-nP", "-a", "-p", strconv.Itoa(pid), "-Ff")
	n := 0
	for line := range strings.SplitSeq(string(b), "\n") {
		if num, ok := strings.CutPrefix(line, "f"); ok {
			if _, err := strconv.Atoi(num); err == nil {
				n++
			}
		}
	}
	if n == 0 {
		t.Fatal("lsof returned no descriptors")
	}
	return n
}

func hookTestLine(t *testing.T, r *bufio.Reader) string {
	t.Helper()
	type result struct {
		s   string
		err error
	}
	ch := make(chan result, 1)
	go func() { s, err := r.ReadString('\n'); ch <- result{s, err} }()
	select {
	case res := <-ch:
		if res.err != nil && !errors.Is(res.err, io.EOF) {
			t.Fatal(res.err)
		}
		return strings.TrimSuffix(res.s, "\n")
	case <-time.After(5 * time.Second):
		t.Fatal("hooked child hung awaiting filesystem operation")
		return ""
	}
}

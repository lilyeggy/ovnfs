package main

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"math/rand/v2"
	"os"
	"os/exec"
	"path/filepath"
	"slices"
	"strings"
	"time"

	"github.com/stencil-hq/ovnfs/api"
	"github.com/stencil-hq/ovnfs/source"
)

const (
	benchFileSize  = 32 << 20
	benchBlockSize = 1 << 20
	benchSample    = 750 * time.Millisecond
	benchBudget    = 23 * time.Second
	benchCleanup   = 3 * time.Second
)

// benchCmd compares native files with new files in a disposable mounted checkout.
type benchCmd struct {
	Hook    bool   `help:"Benchmark the SHM hook instead of the kernel mount."`
	Compare bool   `help:"Compare disk, kernel mount and SHM hook."`
	Suite   string `default:"quick" enum:"quick,full" help:"Select quick I/O or full I/O, metadata and tool workloads."`
	Repo    string `help:"Repository for tree walk and git status (full suite)."`
	Dir     string `arg:"" optional:"" name:"DIR" help:"disk scratch directory (default: daemon state, beside its backing files)"`
}

// Run measures both filesystems without modifying existing files or checkouts.
func (cmd *benchCmd) Run(c *cli) (err error) {
	if cmd.Hook || cmd.Compare || cmd.Suite == "full" || cmd.Repo != "" {
		return cmd.probeBench(c)
	}
	started := time.Now()
	ctx, cancel := context.WithTimeout(c.ctx, benchBudget)
	defer cancel()
	client := *c
	client.ctx, client.json = ctx, false
	defer client.close()
	connection, err := client.client()
	if err != nil {
		return fmt.Errorf("bench: %w", err)
	}
	if connection.Welcome().Proto == "hook" {
		return errors.New("bench: daemon is mountless; use bench --hook")
	}
	dir, err := filepath.EvalSymlinks(orDefault(cmd.Dir, c.state))
	if err != nil {
		return err
	}
	dir, err = filepath.Abs(dir)
	if err != nil {
		return err
	}
	disk, err := os.MkdirTemp(dir, "ovnfs-bench-")
	if err != nil {
		return fmt.Errorf("bench: disk directory: %w", err)
	}
	defer func() { err = errors.Join(err, os.RemoveAll(disk)) }()
	base, err := os.MkdirTemp("", "ovnfs-bench-source-")
	if err != nil {
		return err
	}
	defer func() { err = errors.Join(err, os.RemoveAll(base)) }()
	resolvedBase, err := filepath.EvalSymlinks(base)
	if err != nil {
		return err
	}
	// A temporary directory inside a repository would capture that entire repo.
	root, err := source.Resolve(resolvedBase)
	if err != nil {
		return err
	}
	if root != resolvedBase {
		return fmt.Errorf("bench: temporary directory is inside %s; set TMPDIR outside a repository", root)
	}
	raw, callErr := client.call("new", api.NewArgs{Dir: resolvedBase, Name: filepath.Base(disk)})
	created, err := decodeReply[api.NewReply]("new", raw, callErr)
	if err != nil {
		return fmt.Errorf("bench: creating checkout: %w", err)
	}
	defer func() {
		// Cleanup survives interruption, but cannot consume the benchmark's budget.
		cleanup, stop := context.WithTimeout(context.WithoutCancel(ctx), benchCleanup)
		defer stop()
		client.ctx = cleanup
		if _, removeErr := client.call("rm", api.RmArgs{Checkout: created.Checkout.Name}); removeErr != nil {
			err = errors.Join(err, fmt.Errorf("bench: cleanup failed; run ovnfs rm %s: %w", created.Checkout.Name, removeErr))
		}
	}()
	mount := filepath.Dir(created.Checkout.Path)
	if rel, relErr := filepath.Rel(mount, disk); relErr == nil && filepath.IsLocal(rel) {
		return errors.New("bench: disk directory must be outside the ovnfs mount")
	}
	if !c.json {
		fmt.Fprintf(stderr, "%s %s\n", paint(stderr, styleAccent.Bold(true), "Benchmarking disk and ovnfs"),
			paint(stderr, styleDim, "(about 10s; 26s budget including cleanup)..."))
	}
	// Kernel filesystem calls cannot be canceled by a Go context. A child keeps
	// a stalled mount from holding the CLI past its deadline.
	exe, err := os.Executable()
	if err != nil {
		return err
	}
	worker := exec.CommandContext(ctx, exe, "--state", c.state, "--mount", c.mount, "bench-io", disk, created.Checkout.Path)
	worker.Env = unhookedEnv()
	worker.Stderr = stderr
	worker.WaitDelay = 100 * time.Millisecond
	out, err := worker.Output()
	if ctx.Err() != nil {
		return fmt.Errorf("bench: exceeded time budget or interrupted: %w", ctx.Err())
	}
	if err != nil {
		return fmt.Errorf("bench: I/O worker: %w", err)
	}
	var results []benchRow
	if err := json.Unmarshal(out, &results); err != nil {
		return fmt.Errorf("bench: decoding measurements: %w", err)
	}
	report := benchReport{
		Disk: dir, State: c.state, Mount: mount,
		Mode:      "buffered, OS cache enabled, new files, QD1, final fsync included",
		FileBytes: benchFileSize, SampleSeconds: benchSample.Seconds(),
		Seconds: time.Since(started).Seconds(), Results: results,
	}
	if c.json {
		return json.NewEncoder(stdout).Encode(report)
	}
	fmt.Fprintf(stdout, "%s %s\n%s %s\n%s %s\n",
		paint(stdout, styleBold, "Disk:"), paint(stdout, styleDim, report.Disk),
		paint(stdout, styleBold, "Backing state:"), paint(stdout, styleDim, report.State),
		paint(stdout, styleBold, "Mount:"), paint(stdout, styleDim, report.Mount))
	fmt.Fprintln(stdout, paint(stdout, styleDim, "32 MiB files · single thread / QD1 · buffered I/O (OS cache enabled)"))
	fmt.Fprintln(stdout, paint(stdout, styleDim, "Reads use newly written files; writes include a final fsync. Not raw device speeds."))
	header := []string{"WORKLOAD", "DISK MiB/s", "OVNFS MiB/s", "OVNFS / DISK", "DISK IOPS", "OVNFS IOPS"}
	for i, label := range header {
		header[i] = paint(stdout, styleBold, label)
	}
	rows := [][]string{header}
	for _, r := range results {
		ratioStyle := styleYellow
		if r.Ratio >= 1 {
			ratioStyle = styleGreen
		}
		rows = append(rows, []string{paint(stdout, styleAccent, r.Name),
			paint(stdout, styleDim, fmt.Sprintf("%.1f", r.Disk.MiBPS)),
			paint(stdout, styleBold, fmt.Sprintf("%.1f", r.Ovnfs.MiBPS)),
			paint(stdout, ratioStyle, fmt.Sprintf("%.2fx", r.Ratio)),
			paint(stdout, styleDim, fmt.Sprintf("%.0f", r.Disk.IOPS)),
			paint(stdout, styleBold, fmt.Sprintf("%.0f", r.Ovnfs.IOPS))})
	}
	table(stdout, rows)
	fmt.Fprintln(stdout, paint(stdout, styleDim, fmt.Sprintf("Measured in %.1fs; higher is better.", report.Seconds)))
	return nil
}

// probeSample is a single workload as emitted by the POSIX probe. The same
// executable and arguments measure every transport, including on Linux where
// the Go runtime uses raw syscalls rather than libc.
type probeSample struct {
	Name       string  `json:"name"`
	Unit       string  `json:"unit"`
	Bytes      int64   `json:"bytes,omitempty"`
	Operations int64   `json:"operations,omitempty"`
	Seconds    float64 `json:"seconds"`
	MiBPS      float64 `json:"mib_per_second,omitempty"`
	IOPS       float64 `json:"iops,omitempty"`
	OpsPS      float64 `json:"ops_per_second,omitempty"`
	MS         float64 `json:"total_ms"`
	P50        float64 `json:"p50_us,omitempty"`
	P99        float64 `json:"p99_us,omitempty"`
}

func (s probeSample) value() float64 {
	switch s.Unit {
	case "MiB/s":
		return s.MiBPS
	case "IOPS":
		return s.IOPS
	case "ms":
		return s.MS
	default:
		return s.OpsPS
	}
}

type compareRow struct {
	Name           string       `json:"name"`
	Unit           string       `json:"unit"`
	Disk           *probeSample `json:"disk"`
	Kernel         *probeSample `json:"kernel,omitempty"`
	Hook           *probeSample `json:"hook,omitempty"`
	HookOverDisk   float64      `json:"hook_over_disk,omitempty"`
	HookOverKernel float64      `json:"hook_over_kernel,omitempty"`
}

func benchProbePath() (string, error) {
	if d := os.Getenv("OVNFS_HOOK_PROBES"); d != "" {
		return exec.LookPath(filepath.Join(d, "bench_probe"))
	}
	exe, err := os.Executable()
	if err != nil {
		return "", err
	}
	exe, err = filepath.EvalSymlinks(exe)
	if err != nil {
		return "", err
	}
	dir := filepath.Dir(exe)
	for _, p := range []string{filepath.Join(dir, "ovnfs-bench-probe"), filepath.Join(dir, "hook", "build", "bench_probe"), filepath.Join(dir, "..", "hook", "build", "bench_probe")} {
		if p, err := exec.LookPath(p); err == nil {
			return p, nil
		}
	}
	return "", errors.New("bench: POSIX probe not found; run 'make build' or set OVNFS_HOOK_PROBES to hook/build")
}

func (cmd *benchCmd) probeBench(c *cli) (err error) {
	cl := *c
	cl.json = false
	defer cl.close()
	client, err := cl.client()
	if err != nil {
		return err
	}
	w := client.Welcome()
	kernel, hook := !cmd.Hook || cmd.Compare, cmd.Hook || cmd.Compare
	if kernel && w.Proto == "hook" {
		return errors.New("bench: kernel measurement requires a mounted daemon; use --hook for a mountless daemon")
	}
	var lib string
	if hook {
		if lib, err = resolveHook(w, ""); err != nil {
			return err
		}
	}
	probe, err := benchProbePath()
	if err != nil {
		return err
	}
	scratchParent, err := filepath.Abs(orDefault(cmd.Dir, w.State))
	if err != nil {
		return err
	}
	scratchParent, err = filepath.EvalSymlinks(scratchParent)
	if err != nil {
		return err
	}
	if _, in := virtualDir(w.Mount, scratchParent); in {
		return errors.New("bench: native scratch must be outside the mount")
	}
	disk, err := os.MkdirTemp(scratchParent, "ovnfs-bench-")
	if err != nil {
		return err
	}
	defer func() { err = errors.Join(err, os.RemoveAll(disk)) }()
	base, err := os.MkdirTemp("", "ovnfs-bench-source-")
	if err != nil {
		return err
	}
	defer func() { err = errors.Join(err, os.RemoveAll(base)) }()
	base, err = filepath.EvalSymlinks(base)
	if err != nil {
		return err
	}
	root, err := source.Resolve(base)
	if err != nil {
		return err
	}
	if root != base {
		return fmt.Errorf("bench: set TMPDIR outside %s", root)
	}
	full := cmd.Suite == "full"
	repo := cmd.Repo
	if repo != "" && !full {
		return errors.New("bench: --repo requires --suite full")
	}
	if full {
		path, err := benchRepo(c.ctx, repo, base)
		if err != nil {
			return err
		}
		repo = path
	}
	type target struct{ kind, dir, repo string }
	targets := []target{{"disk", disk, repo}}
	var created []string
	defer func() {
		for _, name := range slices.Backward(created) {
			ctx, cancel := context.WithTimeout(context.WithoutCancel(c.ctx), benchCleanup)
			cl.ctx = ctx
			_, e := cl.call("rm", api.RmArgs{Checkout: name})
			cancel()
			if e != nil {
				err = errors.Join(err, fmt.Errorf("bench cleanup: ovnfs rm %s: %w", name, e))
			}
		}
	}()
	open := func(dir, label string) (string, error) {
		r, err := call[api.NewReply](&cl, "new", api.NewArgs{Dir: dir, Name: filepath.Base(disk) + "-" + label})
		if err != nil {
			return "", err
		}
		created = append(created, r.Checkout.Name)
		return r.Checkout.Path, nil
	}
	var ccArgs []string
	if full {
		for i := range 20 {
			file := fmt.Sprintf("unit%02d.c", i)
			body := fmt.Sprintf("int unit%d(void) { return %d; }\n", i, i)
			if i == 0 {
				body = "int main(void) { return 0; }\n"
			}
			for _, p := range []string{base, disk} {
				if err := os.WriteFile(filepath.Join(p, file), []byte(body), 0600); err != nil {
					return err
				}
			}
			ccArgs = append(ccArgs, file)
		}
	}
	for _, k := range []string{"kernel", "hook"} {
		if k == "kernel" && !kernel || k == "hook" && !hook {
			continue
		}
		d, err := open(base, k)
		if err != nil {
			return err
		}
		t := target{k, d, ""}
		if full {
			t.repo, err = open(repo, k+"-repo")
			if err != nil {
				return err
			}
		}
		targets = append(targets, t)
	}
	var rows []compareRow
	for ti, t := range targets {
		run := func(dir string, args []string) ([]byte, time.Duration, error) {
			ctx, cancel := context.WithTimeout(c.ctx, 90*time.Second)
			defer cancel()
			var worker *exec.Cmd
			if t.kind == "hook" {
				var err error
				worker, err = prepareHookedCommand(hookLaunchSpec{Welcome: w, Lib: lib, Dir: dir, Args: args, Context: ctx})
				if err != nil {
					return nil, 0, err
				}
			} else {
				worker = exec.CommandContext(ctx, args[0], args[1:]...)
				worker.Dir = dir
				worker.Env = unhookedEnv()
			}
			worker.Stderr = stderr
			worker.WaitDelay = time.Second
			start := time.Now()
			out, err := worker.Output()
			return out, time.Since(start), err
		}
		args := []string{probe, orDefault(cmd.Suite, "quick"), t.dir}
		if full {
			args = append(args, t.repo)
			if t.kind == "hook" {
				args = append(args, "--direct")
			}
		}
		out, _, err := run(t.dir, args)
		if err != nil {
			return fmt.Errorf("bench %s: %w", t.kind, err)
		}
		var samples []probeSample
		if err = json.Unmarshal(out, &samples); err != nil {
			return fmt.Errorf("bench probe output: %w", err)
		}
		if full {
			for _, tool := range []struct {
				name, dir  string
				args       []string
				iterations int
			}{{"git status", t.repo, []string{"git", "--no-optional-locks", "status", "--porcelain"}, 5}, {"cc compile + link (20 units)", t.dir, append([]string{"cc", "-o", "bench-executable"}, ccArgs...), 3}} {
				times := make([]time.Duration, tool.iterations)
				for i := range times {
					_, d, err := run(tool.dir, tool.args)
					if err != nil {
						return fmt.Errorf("bench %s %s: %w", t.kind, tool.name, err)
					}
					times[i] = d
				}
				slices.Sort(times)
				median := times[len(times)/2]
				samples = append(samples, probeSample{Name: tool.name, Unit: "ms", Seconds: median.Seconds(), MS: median.Seconds() * 1e3})
			}
		}
		if ti == 0 {
			rows = make([]compareRow, len(samples))
		} else if len(samples) != len(rows) {
			return fmt.Errorf("bench: %s returned a different workload count", t.kind)
		}
		for i := range samples {
			s := &samples[i]
			if ti == 0 {
				rows[i] = compareRow{Name: s.Name, Unit: s.Unit, Disk: s}
			} else if s.Name != rows[i].Name || s.Unit != rows[i].Unit {
				return fmt.Errorf("bench: inconsistent workload %q", s.Name)
			} else if t.kind == "kernel" {
				rows[i].Kernel = s
			} else {
				rows[i].Hook = s
			}
		}
	}
	header := []string{"WORKLOAD", "UNIT", "DISK"}
	if kernel {
		header = append(header, strings.ToUpper(w.Proto))
	}
	if hook {
		header = append(header, "HOOK (SHM)", "HOOK / DISK")
		if kernel {
			header = append(header, "HOOK / MOUNT")
		}
	}
	text := [][]string{header}
	for i := range rows {
		r := &rows[i]
		row := []string{r.Name, r.Unit, fmt.Sprintf("%.2f", r.Disk.value())}
		if kernel {
			row = append(row, fmt.Sprintf("%.2f", r.Kernel.value()))
		}
		if hook {
			ratio := func(base float64) float64 {
				h := r.Hook.value()
				if base == 0 || h == 0 {
					return 0
				}
				if r.Unit == "ms" {
					return base / h
				}
				return h / base
			}
			r.HookOverDisk = ratio(r.Disk.value())
			row = append(row, fmt.Sprintf("%.2f", r.Hook.value()), fmt.Sprintf("%.2fx", r.HookOverDisk))
			if kernel {
				r.HookOverKernel = ratio(r.Kernel.value())
				row = append(row, fmt.Sprintf("%.2fx", r.HookOverKernel))
			}
		}
		text = append(text, row)
	}
	if c.json {
		return json.NewEncoder(stdout).Encode(map[string]any{"suite": cmd.Suite, "proto": w.Proto, "results": rows})
	}
	table(stdout, text)
	return nil
}

// benchRepo picks a real git root or creates an isolated deterministic fixture.
func benchRepo(ctx context.Context, requested, base string) (string, error) {
	dir := orDefault(requested, ".")
	git := exec.CommandContext(ctx, "git", "-C", dir, "rev-parse", "--show-toplevel")
	git.Env = unhookedEnv()
	if b, err := git.Output(); err == nil {
		return strings.TrimSpace(string(b)), nil
	} else if requested != "" {
		return "", fmt.Errorf("bench --repo %s: %w", dir, err)
	}
	repo := filepath.Join(base, "repo")
	if err := os.Mkdir(repo, 0700); err != nil {
		return "", err
	}
	for i := range 1000 {
		if err := os.WriteFile(filepath.Join(repo, fmt.Sprintf("file%04d", i)), []byte("bench\n"), 0600); err != nil {
			return "", err
		}
	}
	for _, args := range [][]string{{"init", "-q"}, {"add", "."}, {"-c", "commit.gpgsign=false", "-c", "core.hooksPath=" + os.DevNull, "-c", "user.name=bench", "-c", "user.email=bench@localhost", "commit", "-qm", "fixture"}} {
		git = exec.CommandContext(ctx, "git", args...)
		git.Dir = repo
		git.Env = unhookedEnv()
		if b, err := git.CombinedOutput(); err != nil {
			return "", fmt.Errorf("bench fixture: %w: %s", err, b)
		}
	}
	return repo, nil
}

type benchReport struct {
	Mode          string     `json:"mode"`
	Disk          string     `json:"disk"`
	State         string     `json:"state"`
	Mount         string     `json:"mount"`
	FileBytes     int        `json:"file_bytes"`
	SampleSeconds float64    `json:"sample_seconds"`
	Seconds       float64    `json:"seconds"`
	Results       []benchRow `json:"results"`
}

type benchRow struct {
	Name       string           `json:"name"`
	BlockBytes int              `json:"block_bytes"`
	Disk       benchMeasurement `json:"disk"`
	Ovnfs      benchMeasurement `json:"ovnfs"`
	Ratio      float64          `json:"ovnfs_over_disk"`
}

type benchMeasurement struct {
	Bytes      int64   `json:"bytes"`
	Operations int64   `json:"operations"`
	Seconds    float64 `json:"seconds"`
	MiBPS      float64 `json:"mib_per_second"`
	IOPS       float64 `json:"iops"`
}

type benchWorkload struct {
	name   string
	block  int
	write  bool
	random bool
}

// benchIOCmd is the killable I/O worker; only bench invokes this hidden verb.
type benchIOCmd struct {
	Disk  string `arg:""`
	Ovnfs string `arg:""`
}

// Run prepares identical files, alternates which filesystem runs first, and emits measurements.
func (cmd *benchIOCmd) Run(c *cli) error {
	results, err := measureBenchFiles(c.ctx, cmd.Disk, cmd.Ovnfs)
	if err != nil {
		return err
	}
	return json.NewEncoder(stdout).Encode(results)
}

// measureBenchFiles is shared by bench and tune's killable workers.
func measureBenchFiles(ctx context.Context, disk, ovnfs string) (results []benchRow, err error) {
	data := make([]byte, benchFileSize)
	rng := rand.NewChaCha8([32]byte{1})
	if _, err := rng.Read(data); err != nil {
		return nil, err
	}
	var files [2]*os.File
	for i, dir := range []string{disk, ovnfs} {
		f, openErr := os.OpenFile(filepath.Join(dir, "io.bin"), os.O_CREATE|os.O_EXCL|os.O_RDWR, 0o600)
		if openErr != nil {
			return nil, openErr
		}
		defer func() { err = errors.Join(err, f.Close()) }()
		files[i] = f
		for offset := 0; offset < len(data); offset += benchBlockSize {
			if err := ctx.Err(); err != nil {
				return nil, err
			}
			if _, err := f.Write(data[offset : offset+benchBlockSize]); err != nil {
				return nil, err
			}
		}
		if err := f.Sync(); err != nil {
			return nil, err
		}
	}
	buffer := make([]byte, benchBlockSize)
	workloads := []benchWorkload{
		{name: "Sequential read (1 MiB)", block: benchBlockSize},
		{name: "Sequential write (1 MiB)", block: benchBlockSize, write: true},
		{name: "Random read (4 KiB)", block: 4096, random: true},
		{name: "Random write (4 KiB)", block: 4096, write: true, random: true},
	}
	results = make([]benchRow, 0, len(workloads))
	for i, workload := range workloads {
		var measurements [2]benchMeasurement
		for _, side := range []int{i % 2, 1 - i%2} {
			measurements[side], err = measureBench(ctx, files[side], workload, data, buffer, benchSample)
			if err != nil {
				return nil, fmt.Errorf("%s on %s: %w", workload.name, files[side].Name(), err)
			}
		}
		results = append(results, benchRow{
			Name: workload.name, BlockBytes: workload.block,
			Disk: measurements[0], Ovnfs: measurements[1], Ratio: measurements[1].MiBPS / measurements[0].MiBPS,
		})
	}
	return results, nil
}

// measureBench wraps within a fixed-size file; writes preserve its seeded bytes.
func measureBench(ctx context.Context, f *os.File, w benchWorkload, data, buffer []byte, duration time.Duration) (benchMeasurement, error) {
	rng := rand.New(rand.NewPCG(1, 2))
	var m benchMeasurement
	started := time.Now()
	deadline := started.Add(duration)
	for offset := 0; time.Now().Before(deadline); {
		if err := ctx.Err(); err != nil {
			return m, err
		}
		if w.random {
			offset = rng.IntN(len(data)/w.block) * w.block
		}
		var n int
		var err error
		if w.write {
			n, err = f.WriteAt(data[offset:offset+w.block], int64(offset))
		} else {
			n, err = f.ReadAt(buffer[:w.block], int64(offset))
		}
		if err != nil {
			return m, err
		}
		if n != w.block {
			return m, io.ErrUnexpectedEOF
		}
		m.Bytes += int64(n)
		m.Operations++
		offset = (offset + w.block) % len(data)
	}
	if w.write {
		if err := f.Sync(); err != nil {
			return m, err
		}
	}
	if err := ctx.Err(); err != nil {
		return m, err
	}
	m.Seconds = time.Since(started).Seconds()
	m.MiBPS = float64(m.Bytes) / (1 << 20) / m.Seconds
	m.IOPS = float64(m.Operations) / m.Seconds
	return m, nil
}

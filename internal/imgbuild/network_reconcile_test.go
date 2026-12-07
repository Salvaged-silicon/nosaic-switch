package imgbuild

import (
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
)

// The taps belong to the datapath daemon, which is supervised with
// restart:always. When it crashes the supervisor restarts it directly -- s6-rc
// is not involved -- so every tap is destroyed and recreated bare, the
// loopback address goes with them, and the boot-time oneshot that would put
// them back is still marked done. The switch then runs for days and silently
// stops routing at a moment nothing logged.
func TestTheNetworkScriptCanReconcile(t *testing.T) {
	for _, want := range []string{
		"RECONCILE_SECS=${NOSAIC_NET_RECONCILE:-0}",
		"apply_ifaces",
		"apply_routes",
	} {
		if !strings.Contains(applyNetwork, want) {
			t.Errorf("the script is missing %q", want)
		}
	}

	// The loop has to come after the one-shot convergence, or a board still
	// waiting for its front-panel ports never reaches it.
	done := strings.Index(applyNetwork, "say done")
	loop := strings.Index(applyNetwork, "RECONCILE_SECS\" -gt 0")
	if done < 0 || loop < 0 {
		t.Fatalf("cannot find the convergence end (%d) or the loop (%d)", done, loop)
	}
	if loop < done {
		t.Error("the reconcile loop runs before convergence finishes")
	}
}

// Unset must mean "converge once and exit". The boot-time service is a oneshot
// and s6-rc waits for it: a script that never returns would hang the boot
// behind a dependency that can never be satisfied.
func TestReconcileIsOffByDefault(t *testing.T) {
	if !strings.Contains(applyNetwork, ":-0}") {
		t.Error("NOSAIC_NET_RECONCILE does not default to 0, so the boot-time " +
			"oneshot would never return")
	}
}

// A healthy switch must not write to its log every interval. apply_ifaces
// skips anything already in the state the file asks for and apply_routes skips
// a route already installed, so a pass with nothing to do is silent -- and the
// loop must not undo that by redirecting their output away either, because
// then a restored address would be invisible too.
func TestAReconcilePassIsNeitherNoisyNorSilenced(t *testing.T) {
	i := strings.Index(applyNetwork, "RECONCILE_SECS\" -gt 0")
	if i < 0 {
		t.Fatal("no reconcile loop")
	}
	body := applyNetwork[i:]
	// Precisely the two calls, not a blanket ban on /dev/null: the guard on
	// the loop legitimately sends `[`'s own error there when the value is not
	// a number, and that is stderr, not anything say() writes.
	for _, call := range []string{"apply_ifaces", "apply_routes"} {
		j := strings.Index(body, call)
		if j < 0 {
			t.Fatalf("the reconcile loop does not call %s", call)
		}
		line := body[j:]
		if k := strings.Index(line, "\n"); k >= 0 {
			line = line[:k]
		}
		if strings.Contains(line, ">/dev/null") || strings.Contains(line, "> /dev/null") {
			t.Errorf("%s redirects its output away, which would hide an address "+
				"being restored -- the one thing worth logging here: %q", call, line)
		}
	}
}

// Execute apply-network.sh with stubbed s6-svstat, nosaic, ip, and sleep to
// prove the reconcile loop:
//   - does NOT re-run apply_vlans while nosd stays at the same PID (preserving
//     live CLI edits),
//   - DOES re-apply and keep retrying across multiple ticks after nosd restarts
//     while the new nosd is still initializing (show caps failing), and
//   - stops re-applying apply_vlans once convergence succeeds.
func TestReconcileRetriesOnNosdRestartAndPreservesLiveEdits(t *testing.T) {
	dir := t.TempDir()
	binDir := filepath.Join(dir, "bin")
	svcDir := filepath.Join(dir, "svc-nosd")
	if err := os.MkdirAll(binDir, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.MkdirAll(svcDir, 0o755); err != nil {
		t.Fatal(err)
	}

	scriptPath := filepath.Join(dir, "apply-network.sh")
	if err := os.WriteFile(scriptPath, []byte(applyNetwork), 0o755); err != nil {
		t.Fatal(err)
	}
	confPath := filepath.Join(dir, "network.conf")
	if err := os.WriteFile(confPath, []byte("vlan 700\n"), 0o644); err != nil {
		t.Fatal(err)
	}

	tickFile := filepath.Join(dir, "tick")
	logFile := filepath.Join(dir, "calls.log")
	_ = os.WriteFile(tickFile, []byte("0\n"), 0o644)

	// Fake sleep advances the tick counter and terminates the loop after tick 4.
	//   tick 0: initial boot pass (pid 100, nosd ready)
	//   tick 1: healthy reconcile (pid 100, nosd ready) -> must NOT run vlan add
	//   tick 2: nosd restarted (pid 200, nosd NOT ready yet) -> runs vlan add (fails), must retry
	//   tick 3: nosd now ready (pid 200, nosd ready) -> retries vlan add (succeeds), converges
	//   tick 4: healthy reconcile (pid 200, nosd ready) -> must NOT run vlan add
	writeStub := func(name, body string) {
		t.Helper()
		if err := os.WriteFile(filepath.Join(binDir, name), []byte("#!/bin/sh\n"+body), 0o755); err != nil {
			t.Fatal(err)
		}
	}
	// Stop the infinite while loop cleanly on tick 5 by killing parent shell.
	writeStub("sleep", `
n=$(cat "`+tickFile+`")
n=$((n + 1))
echo "$n" > "`+tickFile+`"
if [ "$n" -ge 5 ]; then
    kill -TERM $PPID
    exit 0
fi
echo "TICK $n" >> "`+logFile+`"
`)
	writeStub("s6-svstat", `
n=$(cat "`+tickFile+`")
if [ "$n" -lt 2 ]; then
    echo 100
else
    echo 200
fi
`)
	writeStub("nosaic", `
n=$(cat "`+tickFile+`")
echo "NOSAIC tick=$n $*" >> "`+logFile+`"
if [ "$n" -eq 2 ]; then
    echo "dial unix /run/nosd.sock: connection refused" >&2
    exit 1
fi
exit 0
`)
	writeStub("ip", `exit 0`)

	cmd := exec.Command("/bin/sh", scriptPath)
	cmd.Env = []string{
		"PATH=" + binDir + ":/usr/bin:/bin",
		"NOSAIC_NET_CONF=" + confPath,
		"NOSAIC_NET_WAIT=0",
		"NOSAIC_NET_RECONCILE=1",
		"NOSAIC_S6_NOSD_DIR=" + svcDir,
	}
	out, _ := cmd.CombinedOutput()

	logBytes, err := os.ReadFile(logFile)
	if err != nil {
		t.Fatalf("missing calls.log (output=%s): %v", string(out), err)
	}
	log := string(logBytes)

	// Tick 1 (healthy pid 100): must NOT call `nosaic vlan add 700`.
	if strings.Contains(log, "NOSAIC tick=1 vlan add 700") {
		t.Fatalf("tick 1 overwrote live CLI state while nosd PID was unchanged:\n%s", log)
	}
	// Tick 2 (restart to pid 200 while nosd booting): attempts vlan add (fails).
	if !strings.Contains(log, "NOSAIC tick=2 vlan add 700") {
		t.Fatalf("tick 2 did not attempt datapath reapply on nosd restart:\n%s", log)
	}
	// Tick 3 (pid 200 now ready): MUST retry because tick 2 did not converge.
	if !strings.Contains(log, "NOSAIC tick=3 vlan add 700") {
		t.Fatalf("tick 3 did not retry datapath reapply after failed tick 2:\n%s", log)
	}
	// Tick 4 (pid 200 already converged on tick 3): must NOT run vlan add again.
	if strings.Contains(log, "NOSAIC tick=4 vlan add 700") {
		t.Fatalf("tick 4 kept re-applying after convergence:\n%s", log)
	}
}

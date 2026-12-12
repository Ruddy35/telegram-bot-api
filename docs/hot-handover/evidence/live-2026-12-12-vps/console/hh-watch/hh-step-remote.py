#!/usr/bin/env python3
"""Run one step of handover/run_tests.sh on the VPS (detached) and act on its NOW: lines through hh-user locally.

Usage: hh-step-remote.py <step> [NAME=value ...]   (the NAME=value pairs are set for the runner on the VPS)

The step runs on the VPS under setsid nohup, so it doesn't depend on this watcher or on ssh. The watcher follows its
output with `ssh tail -F` (reconnecting if ssh drops, without repeating lines), queues the owner's action for every
NOW: line and runs the actions one at a time. It stops when the VPS has written the step's exit code. Log:
~/hh-watch/<step>-remote-<time>.log. hh-user exit code 42 (auth lost, long flood wait) stops all actions (~/hh-watch/FATAL).
"""
import os
import queue
import re
import shlex
import subprocess
import sys
import threading
import time
from datetime import datetime

HOST = "root@203.0.113.20"
SSH = ["ssh", "-o", "BatchMode=yes", "-o", "ServerAliveInterval=15", "-o", "ServerAliveCountMax=4"]
HOME = os.path.expanduser("~")
HH_USER = os.path.join(HOME, "hh-user-tool", "hh-user")
WATCH = os.path.join(HOME, "hh-watch")
FATAL = os.path.join(WATCH, "FATAL")
OFFLINE_STEPS = ("server-offline", "offline")  # their NOW: lines come from mocks: never act on them

attach = None
if sys.argv[1] == "--attach":  # --attach <step> <remote output>: follow a step that already runs, from its end
    attach = sys.argv[3]
    del sys.argv[1]
step = sys.argv[1]
env_pairs = [a for a in sys.argv[2:] if re.match(r"^[A-Z_][A-Z0-9_]*=", a)]
stamp = datetime.now().strftime("%Y%m%d-%H%M%S")
os.makedirs(WATCH, exist_ok=True)
log_path = os.path.join(WATCH, f"{step}-remote-{stamp}.log")
remote_out = attach or f"/root/hh-run/{step}-{stamp}.out"
remote_rc = remote_out[:-4] + ".rc"
log_lock = threading.Lock()


def ts(t=None):
    return datetime.fromtimestamp(t or time.time()).strftime("%H:%M:%S.%f")[:-3]


def log(msg):
    with log_lock:
        with open(log_path, "a") as f:
            f.write(f"{ts()} {msg}\n")


def ssh(cmd, timeout=60):
    return subprocess.run(SSH + [HOST, cmd], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, text=True, timeout=timeout)


def action_for(line):
    m = re.search(r"NOW: send m(\d+) to the bot, press b\1, then block and unblock the bot", line)
    if m:
        return ["act", m.group(1)]
    m = re.search(r"NOW: press button b(\d+) .*?(\d+) times", line)
    if m:
        return ["press", m.group(1), m.group(2), "15s"]
    m = re.search(r"NOW: press button b(\d+) now", line)
    if m:
        return ["press", m.group(1), "1"]
    return None


actions = queue.Queue()
fatal = threading.Event()
summary = []


def worker():
    while True:
        item = actions.get()
        if item is None:
            return
        t_seen, cmd = item
        if fatal.is_set() or os.path.exists(FATAL):
            log(f"SKIPPED (fatal earlier): {' '.join(cmd)}")
            summary.append((ts(t_seen), " ".join(cmd), "skipped", None, None))
            continue
        t0 = time.time()
        log(f"ACTION start {' '.join(cmd)} (NOW seen {ts(t_seen)}, queued {t0 - t_seen:.2f} s)")
        p = subprocess.run([HH_USER] + cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        for out in p.stdout.splitlines():
            log(f"  hh-user: {out}")
        took = time.time() - t0
        log(f"ACTION end {' '.join(cmd)} rc={p.returncode} in {took:.1f} s")
        summary.append((ts(t_seen), " ".join(cmd), p.returncode, round(t0 - t_seen, 2), round(took, 1)))
        if p.returncode == 42:
            fatal.set()
            with open(FATAL, "w") as f:
                f.write(f"{ts()} {step}: {' '.join(cmd)}\n{p.stdout}\n")
            log("FATAL: account error, no more actions")


important = re.compile(r"NOW:|PASS|FAIL|RESULT|ERROR|WARNING|AUTH_KEY|ABORT|abort|run directory|built from|"
                       r"restart requested|routing|Route|setup error|run error|Traceback|== ")


def follow(lines_seen):
    """Streams the remote output from line lines_seen + 1; returns the number of lines seen when ssh ends."""
    # stdbuf -oL: tail writes into the pipe of ssh, which is block-buffered otherwise (4 KB)
    # wait until the file exists: a tail -F started before it showed nothing until the end of the step
    q = shlex.quote(remote_out)
    cmd = f"while [ ! -e {q} ]; do sleep 0.2; done; exec stdbuf -oL tail -n +{lines_seen + 1} -F {q} 2>/dev/null"
    p = subprocess.Popen(SSH + [HOST, cmd], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                         stderr=subprocess.DEVNULL, text=True, bufsize=1)
    followers.append(p)
    for line in p.stdout:
        lines_seen += 1
        line = line.rstrip("\n")
        if important.search(line):
            log(f"| {line}")
        if "NOW:" in line and step in OFFLINE_STEPS:
            log(f"IGNORED (offline step, the NOW line is of a mock): {line}")
        elif "NOW:" in line:
            cmd_ = action_for(line)
            if cmd_ is None:
                log(f"UNHANDLED NOW line: {line}")
            else:
                actions.put((time.time(), cmd_))
        if done.is_set():
            break
    return lines_seen


followers = []
done = threading.Event()
state = {"lines": 0}


def follower_loop():
    while not done.is_set():
        state["lines"] = follow(state["lines"])
        if not done.is_set():
            log(f"tail ended after {state['lines']} lines; reconnecting")
            time.sleep(2)


def main():
    t_start = time.time()
    # NAME='value': a quoted whole pair isn't an assignment for the shell (exit code 127 for a value with spaces)
    env = " ".join(p.split("=", 1)[0] + "=" + shlex.quote(p.split("=", 1)[1]) for p in env_pairs)
    inner = (f"cd /root/hh-src && {env} handover/run_tests.sh {shlex.quote(step)} > {remote_out} 2>&1; "
             f"echo $? > {remote_rc}")
    start = (f"mkdir -p /root/hh-run && setsid nohup bash -c {shlex.quote(inner)} < /dev/null > /dev/null 2>&1 &")
    if attach:
        n = ssh(f"wc -l < {shlex.quote(remote_out)}").stdout.strip()
        state["lines"] = int(n) if n.isdigit() else 0
        log(f"attach to {remote_out} from line {state['lines'] + 1} (earlier NOW lines are not acted on)")
    # the reader and the worker start first; the step is started without waiting for its ssh: 'ssh -f' with a captured
    # stdout kept subprocess.run waiting until the step ended, so the reader got every line at the end
    threading.Thread(target=worker, daemon=True).start()
    ft = threading.Thread(target=follower_loop, daemon=True)
    ft.start()
    if not attach:
        log(f"start on {HOST}: {env} handover/run_tests.sh {step} (output {remote_out})")
        starter = subprocess.Popen(SSH + ["-n", HOST, start], stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                                   stderr=subprocess.DEVNULL)
        try:
            starter.wait(timeout=20)
        except subprocess.TimeoutExpired:
            starter.kill()  # the step runs under setsid on the VPS and doesn't depend on this ssh
    rc = None
    while rc is None:
        time.sleep(15)
        try:
            out = ssh(f"cat {remote_rc} 2>/dev/null", timeout=30).stdout.strip()
        except subprocess.TimeoutExpired:
            out = ""
        if re.fullmatch(r"\d+", out):
            rc = out
    time.sleep(5)  # let the follower read the last lines
    done.set()
    for p in followers:
        try:
            p.terminate()
        except Exception:
            pass
    while not actions.empty():
        time.sleep(1)
    actions.put(None)
    time.sleep(1)
    tail = ssh(f"grep -E '^(== |ERROR)' {remote_out} | tail -n 6", timeout=60).stdout
    for line in tail.splitlines():
        log(f"runner: {line}")
    log(f"done: rc={rc} duration={time.time() - t_start:.0f} s, lines {state['lines']}")
    for s in summary:
        log(f"summary action: NOW {s[0]} {s[1]} rc={s[2]} delay={s[3]} s took={s[4]} s")


if __name__ == "__main__":
    main()

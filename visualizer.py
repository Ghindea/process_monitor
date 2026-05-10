#!/usr/bin/env python3
"""
Live memory-access visualizer for pebs_tracer.
Reads line-delimited JSON from FIFO and shows dynamic histograms.

JSON SAMPLE format:
  {"type":"SAMPLE","ts":<ns>,"op":"READ"|"WRITE",
   "obj":"<data-region>","bucket":<int>,
   "ip_obj":"<code-object>","ip_bucket":<int>}

JSON STATS format (every 2s):
  {"type":"STATS","read":<n>,"write":<n>,"lost":<n>,"pid":<n>,"binary":"<name>"}

Usage:
  python3 visualizer.py [window_seconds]
  Default window: 10 seconds (sliding).
"""

import os, sys, json, threading, time, signal, fcntl
from collections import defaultdict, deque

import matplotlib
matplotlib.use('TkAgg')
import matplotlib.pyplot as plt
import matplotlib.animation as animation

FIFO_PATH      = "/tmp/pebs_tracer.fifo"
DEFAULT_WINDOW = 10

# ── Data model ────────────────────────────────────────────────────────────────

class Visualizer:
    def __init__(self, window=DEFAULT_WINDOW):
        self.window   = window
        self.lock     = threading.Lock()
        self.running  = True
        # ring of (arrival_ns, op, data_obj, data_bucket, ip_obj, ip_bucket)
        self.ring     = deque()
        # stats from tracer
        self.stats    = {"read": 0, "write": 0, "lost": 0,
                         "pid": 0, "binary": "?"}

    def read_fifo(self):
        while self.running:
            try:
                # O_NONBLOCK: open() returns immediately (ENXIO) if no writer is
                # present, instead of blocking forever on the current FIFO inode.
                # This lets us pick up a new FIFO when the tracer restarts.
                fd = os.open(FIFO_PATH, os.O_RDONLY | os.O_NONBLOCK)
                # Switch back to blocking so the read loop doesn't busy-spin.
                fcntl.fcntl(fd, fcntl.F_SETFL,
                            fcntl.fcntl(fd, fcntl.F_GETFL) & ~os.O_NONBLOCK)
                fh = os.fdopen(fd, 'r')
            except OSError:
                time.sleep(0.5)
                continue
            try:
                with fh:
                    print(f"[visualizer] Connected to {FIFO_PATH}")
                    for line in fh:
                        if not self.running:
                            break
                        line = line.strip()
                        if not line:
                            continue
                        try:
                            r = json.loads(line)
                            kind = r.get('type', 'SAMPLE')

                            if kind == 'STATS':
                                with self.lock:
                                    self.stats.update({
                                        k: r[k] for k in
                                        ('read','write','lost','pid','binary')
                                        if k in r
                                    })

                            elif kind == 'SAMPLE':
                                op      = r.get('op', r.get('type', 'READ'))
                                dobj    = r.get('obj',      '[unknown]')
                                dbkt    = int(r.get('bucket',    0))
                                iobj    = r.get('ip_obj',   '[unknown]')
                                ibkt    = int(r.get('ip_bucket', 0))
                                arrival = time.time_ns()
                                with self.lock:
                                    self.ring.append(
                                        (arrival, op, dobj, dbkt, iobj, ibkt))

                        except (json.JSONDecodeError, ValueError):
                            pass
            except OSError:
                pass
            except KeyboardInterrupt:
                break
        self.running = False

    def snapshot(self):
        now_ns    = time.time_ns()
        cutoff_ns = now_ns - int(self.window * 1e9)
        with self.lock:
            while self.ring and self.ring[0][0] < cutoff_ns:
                self.ring.popleft()
            records = list(self.ring)
            stats   = dict(self.stats)
        return records, stats

    @staticmethod
    def aggregate(records):
        # data_bkts[op][obj][bucket] = count
        data_bkts = defaultdict(lambda: defaultdict(lambda: defaultdict(int)))
        # code_hits[op][ip_obj] = count
        code_hits = defaultdict(lambda: defaultdict(int))
        for (_ts, op, dobj, dbkt, iobj, _ibkt) in records:
            data_bkts[op][dobj][dbkt] += 1
            code_hits[op][iobj]       += 1
        return data_bkts, code_hits


# ── Animation ─────────────────────────────────────────────────────────────────

BG_DARK  = '#1a1a2e'
BG_PANEL = '#0d1b2a'
COLORS   = {'READ': '#4fc3f7', 'WRITE': '#ef9a9a'}
SPINE_C  = '#334455'

def _ax_style(ax, title, color):
    ax.set_facecolor(BG_PANEL)
    ax.set_title(title, color=color, fontsize=8, pad=3)
    ax.tick_params(colors='#888', labelsize=6)
    for sp in ax.spines.values():
        sp.set_edgecolor(SPINE_C)

def make_animation(vis):
    fig = plt.figure(figsize=(17, 9))
    fig.patch.set_facecolor(BG_DARK)
    fig.canvas.mpl_connect('close_event', lambda _: setattr(vis, 'running', False))

    def draw(_frame):
        fig.clf()
        fig.patch.set_facecolor(BG_DARK)

        records, stats = vis.snapshot()
        n_win = len(records)

        # ── suptitle ─────────────────────────────────────────────────────────
        pid_str = f"PID={stats['pid']}  {stats['binary']}" if stats['pid'] else ""
        fig.suptitle(
            f"Memory Access Trace  —  last {vis.window}s window  "
            f"| window={n_win} samples  "
            f"| total READ={stats['read']}  WRITE={stats['write']}  "
            f"LOST={stats['lost']}  {pid_str}",
            color='white', fontsize=9, y=0.98)

        if not records:
            ax = fig.add_subplot(1, 1, 1)
            ax.set_facecolor(BG_DARK)
            ax.text(0.5, 0.5,
                    f'Waiting for samples …\n'
                    f'(total received: READ={stats["read"]}  WRITE={stats["write"]})',
                    ha='center', va='center', color='white', fontsize=14,
                    transform=ax.transAxes)
            ax.set_xticks([]); ax.set_yticks([])
            return

        data_bkts, code_hits = Visualizer.aggregate(records)
        ops       = [t for t in ['READ', 'WRITE'] if t in data_bkts]
        data_objs = sorted({obj for t in data_bkts for obj in data_bkts[t]})

        if not ops or not data_objs:
            return

        n_cols   = len(ops)            # one column per READ / WRITE
        n_data   = len(data_objs)      # one row per data object
        n_rows   = n_data + 1          # +1 for code objects row

        gs = fig.add_gridspec(n_rows, n_cols,
                               hspace=0.60, wspace=0.35,
                               left=0.07, right=0.97,
                               top=0.93,  bottom=0.06)

        # ── Data-region histograms ────────────────────────────────────────────
        for row, obj in enumerate(data_objs):
            for col, op in enumerate(ops):
                ax = fig.add_subplot(gs[row, col])
                c  = COLORS[op]
                bkt_data = data_bkts[op].get(obj, {})
                short = obj if len(obj) <= 24 else '…' + obj[-22:]

                if bkt_data:
                    bkts   = sorted(bkt_data.keys())
                    counts = [bkt_data[b] for b in bkts]
                    ax.bar(bkts, counts, color=c, edgecolor='none',
                           alpha=0.85, width=max(0.8, 0.6))
                    ax.set_xlabel('bucket index (4 KB each)', color='#aaa', fontsize=7)
                    ax.set_ylabel('count', color='#aaa', fontsize=7)
                else:
                    ax.text(0.5, 0.5, 'no data', ha='center', va='center',
                            color='#555', transform=ax.transAxes, fontsize=9)

                _ax_style(ax, f'{op}  |  {short}', c)

        # ── Code-object bar charts (bottom row) ──────────────────────────────
        for col, op in enumerate(ops):
            ax   = fig.add_subplot(gs[n_data, col])
            c    = COLORS[op]
            hits = code_hits.get(op, {})

            if hits:
                top    = sorted(hits.items(), key=lambda x: -x[1])[:10]
                labels = [o if len(o) <= 20 else '…' + o[-18:] for o, _ in top]
                vals   = [cnt for _, cnt in top]
                ypos   = range(len(labels))
                ax.barh(list(ypos), vals, color=c, edgecolor='none', alpha=0.85)
                ax.set_yticks(list(ypos))
                ax.set_yticklabels(labels, fontsize=7, color='#ccc')
                ax.invert_yaxis()
                ax.set_xlabel('sample count', color='#aaa', fontsize=7)
            else:
                ax.text(0.5, 0.5, 'no data', ha='center', va='center',
                        color='#555', transform=ax.transAxes, fontsize=9)

            _ax_style(ax, f'{op}  |  top code objects', c)

    ani = animation.FuncAnimation(fig, draw, interval=700, cache_frame_data=False)
    return fig, ani


# ── Entry point ───────────────────────────────────────────────────────────────

def main():
    window = DEFAULT_WINDOW
    if len(sys.argv) > 1:
        try:
            window = float(sys.argv[1])
        except ValueError:
            print(f"Usage: {sys.argv[0]} [window_seconds]")
            sys.exit(1)

    vis = Visualizer(window=window)
    t   = threading.Thread(target=vis.read_fifo, daemon=True)
    t.start()

    print(f"[visualizer] Sliding window: {window}s  |  Ctrl-C to quit")
    signal.signal(signal.SIGINT, lambda *_: sys.exit(0))

    fig, ani = make_animation(vis)
    try:
        plt.show()
    except KeyboardInterrupt:
        pass
    finally:
        vis.running = False


if __name__ == '__main__':
    main()

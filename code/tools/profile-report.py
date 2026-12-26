#!/usr/bin/env python3
"""Where a game's PS4 CPU time goes: one ranked report from the profiler's logs.

    tools/profile-report.py <samples.log> <frametime.log> [eden-cli ELF] [options]

    --skip S          leave out the first S seconds (loading; default 60)
    --game NAME       title for the report (default: the game file named in the logs)
    --symbolizer P    llvm-symbolizer to use (default: llvm-symbolizer, then llvm-symbolizer-21)
    --top N           functions listed per thread group (default 15)

Both logs come from /data/switch-emu/logs/ after a run with the profiler on (Settings > Overlay &
debug > Profiler, or the flag file /data/switch-emu/profiler-on). frametime.log (one "sec" line a
second, "place"/"coreload" lines every 10 s; externals/ps4sup/sampler.cpp) gives the frame rate,
frame times and how each group of threads spent its time; samples.log (10 s windows) gives the
addresses behind it. The ELF must be the eden-cli of the same build (the logs name the version;
the build container keeps them as /build/oelf/eden-cli-v<version>.elf, releases/ and out/ too).
Without an ELF the report still has the time table, just no function names.

Units: "% core" = share of one PS4 CPU core (8 Jaguar cores at 1.6 GHz, ~7 usable by a game),
summed over the threads of a group; "ms/frame" = that time divided by the frames shown.
See docs/DEVELOPMENT.md ("Profiling (1.2.0)") for what each figure means and how exact it is.
"""
import argparse
import collections
import re
import shutil
import statistics
import subprocess
import sys

KINDS = ["jit", "disp", "eden", "lock", "wait", "gpuwait", "sys"]
GROUP_TITLES = {
    "core": "Emulated CPU cores (CPUCore_*)",
    "gputhr": "GPU emulation thread (GPU)",
    "vk": "Vulkan worker / present / fences",
    "shader": "Shader + texture workers",
    "hle": "HLE service threads",
    "prof": "Profiler + watchdog (overhead)",
    "other": "Other (main loop, timing, SDL)",
}


def group_of(name):
    """Same rule as groupOf() in sampler.cpp."""
    if name.startswith("CPUCore_") or name == "CPUThread":
        return "core"
    if name == "GPU":
        return "gputhr"
    if name in ("VulkanWorker", "VulkanPresent", "GPUFencingThread"):
        return "vk"
    if name.startswith("VkPipeline") or name == "TextureDecoder" or name.startswith("Shader"):
        return "shader"
    if name in ("sampler", "watchdog"):
        return "prof"
    if name in ("main", "HostTiming") or name.startswith("SDL"):
        return "other"
    return "hle"


# What an emulator function is for, first match wins (demangled names from llvm-symbolizer).
FUNC_CATEGORIES = [
    ("fastmem faults", r"ExceptionHandler|SigHandler|FastmemCallback|PS4Arena::(NoteFault|.*Fault)|ps4_dram_fault|"
                       r"ps4_fastmem|ps4_fault|ps4_jit_fault"),
    ("JIT compiler", r"^Dynarmic::(IR::|Optimization::|A64::Translate|A32::Translate|A64::TranslatorVisitor|"
                     r"A32::TranslatorVisitor|A64::Decode|A32::Decode|Backend::X64::(EmitX64|A64EmitX64|A32EmitX64|RegAlloc|Argument|"
                     r"BlockOfCode::(Emit|Gen|Allocate)|EmitContext|Emit[A-Z]))|Xbyak::|PS4NoteCompile|"
                     r"Jit::Impl::(Compile|GetBasicBlock)|PerfMap"),
    ("memory slow path", r"^Core::Memory::|Memory::Impl|DeviceMemoryManager|ReadBlock|WriteBlock|"
                         r"Dynarmic.*Callbacks::(Memory|Read|Write|Exclusive)|MemoryRead|MemoryWrite|"
                         r"Common::PageTable|RasterizerReadMemory|GuestMemory"),
    ("dynarmic runtime", r"^Dynarmic::|ArmDynarmic|DynarmicCallbacks|DynarmicCP15"),
    ("scheduler / fibers", r"KScheduler|Common::Fiber|boost::context|PhysicalCore|CoreTiming|KThread::(Wait|Sleep|"
                           r"SetState)|KHardwareTimer|Kernel::.*Schedul"),
    ("HLE services / IPC", r"^Service::|HLERequestContext|Kernel::K(Server|Client)(Session|Port)|Kernel::KSession|"
                           r"Kernel::Svc::SendSyncRequest|^IPC::|Nvnflinger|Nvidia::"),
    ("kernel / SVC", r"^Kernel::"),
    ("GPU commands", r"^Tegra::(DmaPusher|Engines|Control|.*Maxwell|.*Macro|.*Fermi|.*Kepler|CDmaPusher|Host1x)|"
                     r"Tegra::Engines|MacroJIT|MacroInterpreter"),
    ("buffer cache", r"BufferCache|StagingBuffer|BufferBase|UniformBuffer"),
    ("texture cache", r"TextureCache|Texture::|ASTC|Decoders::|Swizzle|Unswizzle|ImageBase|ImageView|BlitImage|"
                      r"TextureDecoder|Accelerated"),
    ("shaders / pipelines", r"^Shader::|PipelineCache|GraphicsPipeline|ComputePipeline|Spirv|ShaderNotify|"
                            r"ShaderCache|nir_|aco::|aco_|radv_(shader|pipeline|compile)|spirv_to_nir|vtn_"),
    ("Vulkan / RADV driver", r"^radv_|^ac_|^vk_|^si_|ps4_wait_seq|ac_drm|^Vulkan::|^vk::|wsi_|^util_|^ralloc|"
                             r"^_mesa|^mesa_|^u_|sync_"),
    ("other GPU emulation", r"^Tegra::|^VideoCommon::|^VideoCore::"),
    ("audio", r"^AudioCore::|^Audio|Opus"),
    # 1.1.0 (agent AY): emulated TLS (-femulated-tls: every thread_local read outside ps4_runtime.cpp) has its own
    # line; before, "^__" put it under copies.
    ("emulated TLS", r"__emutls_get_address|^thread-local initialization routine|^TLS init function"),
    ("libc / copies", r"^(memcpy|memmove|memset|__memcpy|__memmove|__memset|strlen|bzero)|^std::|^__"),
]
FUNC_RE = [(name, re.compile(rx)) for name, rx in FUNC_CATEGORIES]

# What a waiting/locking call chain was waiting for (names anywhere in the chain).
WAIT_CATEGORIES = [
    ("waiting for the Vulkan worker thread", r"Scheduler::WaitWorker"),
    ("PS4 memory arena (protect / map lock)", r"PS4Arena::(Update|Protect|Map|Unmap)"),
    ("GPU thread idle (waiting for guest GPU commands)", r"CommandDataContainer|GPUThread::|ThreadManager::"),
    ("GPU fence / submission wait", r"ps4_wait_seq|ac_drm|radv_.*[Ww]ait|WaitForFences|WaitSemaphores|"
                                    r"MasterSemaphore|Scheduler::Wait|GPUFencing|FenceManager|QueueWaitIdle|"
                                    r"DeviceWaitIdle|WaitForImageOffScreen|vk_sync"),
    ("idle core (no guest thread to run)", r"PhysicalCore::Idle|KScheduler.*Idle|IdleThread"),
    ("guest thread switch / scheduler", r"KScheduler|Fiber|PhysicalCore|KThread"),
    ("shader / pipeline work", r"Pipeline|Shader"),
    ("queue / event between threads", r"ThreadWorker|Common::Event|SPSCQueue|MPSCQueue|ThreadSafe|"
                                      r"condition_variable_any|StatefulThreadWorker|Common::Semaphore|GPU::Impl|"
                                      r"ThreadManager|SynchState|CommandQueue"),
    ("lock", r"mutex::lock|SpinLock|recursive_mutex|shared_mutex|scoped_lock|lock_guard|unique_lock<.*>::lock"),
    ("sleep / timer", r"sleep_for|sleep_until|nanosleep|usleep|SDL_Delay|HostTiming|CoreTiming|SteadyClock"),
]
WAIT_RE = [(name, re.compile(rx)) for name, rx in WAIT_CATEGORIES]


# A demangled name may start with its return type: "std::__1::optional<bool> Dynarmic::A32::DecodeASIMD<...>(...)"
# (function templates). 1.1.0 (agent AY): match on the function's own name, or "^std::" filed the A32 decoders
# under "libc / copies" (MK8D: "memcpy 23.9% core" was really Dynarmic::A32::DecodeASIMD/DecodeVFP).
RETURN_TYPE_RE = re.compile(r"^(?:const )?[\w:]+(?:<[^()]*>)?[*&]* (?=[A-Za-z_][\w]*::)")


def categorize(name):
    if not name.startswith("operator") and "operator " not in name.split("(", 1)[0]:
        name = RETURN_TYPE_RE.sub("", name, count=1)
    for cat, rx in FUNC_RE:
        if rx.search(name):
            return cat
    return "other"


def parse_kv(line):
    out = {}
    for word in line.split():
        if "=" in word:
            k, v = word.split("=", 1)
            out[k] = v
    return out


def fnum(v, default=0.0):
    try:
        return float(v)
    except (TypeError, ValueError):
        return default


# --------------------------------------------------------------------------------- reading logs
def read_frametime(path, skip):
    info = {"secs": [], "place": [], "coreload": [], "header": [], "version": None, "game": None}
    for line in open(path, errors="replace"):
        line = line.rstrip("\n")
        if line.startswith("#"):
            info["header"].append(line[1:].strip())
            m = re.search(r"version (\S+), game (.+)$", line)
            if m:
                info["version"], info["game"] = m.group(1), m.group(2)
            continue
        kind = line.split(" ", 1)[0]
        kv = parse_kv(line)
        if fnum(kv.get("t"), -1) < skip:
            continue
        if kind == "sec":
            info["secs"].append(kv)
        elif kind == "place":
            info["place"].append(kv)
        elif kind == "coreload":
            loads = {}
            for m in re.finditer(r"cpu(\d)=(\d+)\[([^\]]*)\]", line):
                loads[int(m.group(1))] = (float(m.group(2)), m.group(3))
            info["coreload"].append(loads)
    return info


def read_samples(path, skip):
    """Per thread group: samples per (kind, address), totals, chains, guest functions."""
    data = {
        "version": None, "game": None, "windows": 0,
        "total": collections.Counter(),                       # group -> samples
        "addr": collections.defaultdict(collections.Counter),  # group -> (kind, addr) -> samples
        "chains": collections.defaultdict(collections.Counter),  # group -> tuple(pcs) -> samples
        "gfn": collections.Counter(),                          # (func, name) -> samples (core group)
        "kind_total": collections.defaultdict(collections.Counter),  # group -> jit/eden/sys -> samples
        "thread_total": collections.Counter(),
        "thread_busy": collections.defaultdict(list),
    }
    group = None
    n = 0
    seen_t = set()
    for line in open(path, errors="replace"):
        if line.startswith("eden sampler: version"):
            m = re.search(r"version (\S+), game (.+)$", line.rstrip("\n"))
            if m:
                data["version"], data["game"] = m.group(1), m.group(2)
            continue
        m = re.match(r"== ([\d.]+) s, (.+?): (\d+) samples(?:, CPU (\d+)% busy)?(?:: jit (\d+)%, eden (\d+)%, sys (\d+)%)?",
                     line)
        if m:
            t = float(m.group(1))
            if t < skip:
                group = None
                continue
            seen_t.add(t)
            name = m.group(2)
            group, n = group_of(name), int(m.group(3))
            data["total"][group] += n
            data["thread_total"][name] += n
            if m.group(4) is not None:
                data["thread_busy"][name].append(int(m.group(4)))
            if m.group(5) is not None:
                for kind, v in zip(("jit", "eden", "sys"), m.group(5, 6, 7)):
                    data["kind_total"][group][kind] += int(v) / 100.0 * n
            continue
        if group is None:
            continue
        m = re.match(r"\s+([\d.]+)% (jit|elf|sys<-elf|sys) (0x[0-9a-f]+)", line)
        if m:
            data["addr"][group][(m.group(2), int(m.group(3), 16))] += float(m.group(1)) / 100.0 * n
            continue
        m = re.match(r"\s+chain\s+([\d.]+)%((?: 0x[0-9a-f]+)+)", line)
        if m:
            pcs = tuple(int(x, 16) for x in m.group(2).split())
            data["chains"][group][pcs] += float(m.group(1)) / 100.0 * n
            continue
        m = re.match(r"\s+gfn\s+([\d.]+)% (0x[0-9a-f]+) (.*?) size ", line)
        if m and group == "core":
            data["gfn"][(int(m.group(2), 16), m.group(3))] += float(m.group(1)) / 100.0 * n
    data["windows"] = len(seen_t)
    return data


def symbolize(elf, addresses, symbolizer):
    addresses = sorted(set(addresses))
    if not elf or not addresses:
        return {}
    tool = symbolizer or shutil.which("llvm-symbolizer") or shutil.which("llvm-symbolizer-21")
    if not tool:
        print("(no llvm-symbolizer found: no function names)", file=sys.stderr)
        return {}
    out = subprocess.run([tool, "--obj=" + elf, "--demangle", "--functions=linkage", "--no-inlines"],
                         input="\n".join(hex(a) for a in addresses), capture_output=True, text=True).stdout
    blocks = [b.strip().split("\n") for b in out.strip().split("\n\n")]
    names = {}
    for addr, block in zip(addresses, blocks):
        name = block[0] if block and block[0] not in ("??", "") else hex(addr)
        names[addr] = shorten(name)
    return names


def shorten(name):
    """Drops argument lists and template arguments so one function is one line."""
    out, depth = [], 0
    i = 0
    while i < len(name):
        c = name[i]
        if c in "<(":
            # keep operator< / operator() as they are
            if name[max(0, i - 8):i].endswith("operator"):
                out.append(c)
            else:
                depth += 1
        elif c in ">)":
            if depth > 0:
                depth -= 1
            else:
                out.append(c)
        elif depth == 0:
            out.append(c)
        i += 1
    s = "".join(out).replace("std::__1::", "std::").strip()
    return s[:110]


# --------------------------------------------------------------------------------- the report
def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("samples")
    ap.add_argument("frametime")
    ap.add_argument("elf", nargs="?")
    ap.add_argument("--skip", type=float, default=60.0)
    ap.add_argument("--game")
    ap.add_argument("--symbolizer")
    ap.add_argument("--top", type=int, default=15)
    a = ap.parse_args()

    ft = read_frametime(a.frametime, a.skip)
    sm = read_samples(a.samples, a.skip)
    secs = ft["secs"]
    game = a.game or ft["game"] or sm["game"] or "?"
    version = ft["version"] or sm["version"] or "?"
    print(f"# Profile: {game}")
    print()
    print(f"Build {version}; {len(secs)} s of frametime.log and {sm['windows']} sample windows after the first "
          f"{a.skip:.0f} s.")
    if ft["version"] and sm["version"] and (ft["version"], ft["game"]) != (sm["version"], sm["game"]):
        print(f"WARNING: the two logs are from different runs (frametime.log: {ft['version']} {ft['game']}; "
              f"samples.log: {sm['version']} {sm['game']}).")
    elif ft["version"] and not sm["version"]:
        print("WARNING: samples.log has no version line: it is older than 1.1.0, so not from this run.")
    if a.elf:
        if version != "?" and version not in a.elf:
            print(f"WARNING: the ELF ({a.elf}) does not look like v{version}: function names may be wrong.")
    else:
        print("No ELF given: addresses are not named.")
    if not secs:
        print("\nframetime.log has no 'sec' lines after the skip: nothing to report (was the profiler on? "
              "try --skip 0).")
        return

    def avg(key, rows=secs):
        vals = [fnum(r.get(key)) for r in rows if key in r]
        return sum(vals) / len(vals) if vals else 0.0

    frames = sum(fnum(r.get("frames")) for r in secs)
    fps = frames / len(secs)
    fps_list = sorted(fnum(r.get("fps")) for r in secs)
    p95s = [fnum(r.get("ft_p95")) for r in secs if "ft_p95" in r]
    avgs = [fnum(r.get("ft_avg")) for r in secs if "ft_avg" in r]
    print()
    print("## Speed")
    print()
    print(f"- frame rate: {fps:.1f} fps on average (median {statistics.median(fps_list):.1f}, slowest second "
          f"{fps_list[0]:.1f}, fastest {fps_list[-1]:.1f})")
    if avgs:
        print(f"- frame time: {statistics.mean(avgs):.1f} ms on average, p95 {statistics.median(p95s):.1f} ms "
              f"(median of the per-second p95s), worst p95 {max(p95s):.1f} ms")
    stalls = [r for r in secs if "no_frame_ms" in r]
    if stalls:
        print(f"- {len(stalls)} seconds without any frame (loading or a stall)")
    gpu_busy = avg("gpu_busy") if any("gpu_busy" in r for r in secs) else None
    hostwait = avg("gpu_hostwait") if any("gpu_hostwait" in r for r in secs) else None
    if gpu_busy is not None:
        print(f"- PS4 GPU busy: {gpu_busy:.0f}% of the time (max second {max(fnum(r.get('gpu_busy')) for r in secs):.0f}%)"
              + (f"; the presenter waited for the GPU {hostwait:.1f}% of the time" if hostwait is not None else ""))
    proc = avg("proc_busy")
    if proc:
        print(f"- whole app: {proc:.0f}% core of ~700% usable ({avg('unreg_busy'):.0f}% in threads the profiler "
              f"doesn't know by name)")
    for h in ft["header"]:
        if "GPU timestamp clock" in h:
            print(f"- {h}")
    ms_per_core_pct = (1000.0 / fps / 100.0) if fps > 0 else 0.0  # ms/frame for 1 % of a core

    # Emulator functions per group, by category (from samples.log).
    elf_addrs = [addr for g in sm["addr"].values() for (k, addr) in g if k in ("elf", "sys<-elf")]
    chain_addrs = [pc for g in sm["chains"].values() for c in g for pc in c]
    names = symbolize(a.elf, elf_addrs + chain_addrs, a.symbolizer)

    def eden_split(group):
        """Share of the group's eden samples per FUNC_CATEGORY (sums to 1 over the listed ones)."""
        cats = collections.Counter()
        for (kind, addr), count in sm["addr"][group].items():
            if kind == "elf":
                cats[categorize(names[addr]) if addr in names else "unnamed"] += count
        listed = sum(cats.values())
        return {c: v / listed for c, v in cats.items()} if listed else {}

    def chain_split(group):
        cats = collections.Counter()
        for pcs, count in sm["chains"][group].items():
            text = " ".join(names.get(pc, "") for pc in pcs)
            cat = next((c for c, rx in WAIT_RE if rx.search(text)), None)
            if cat is None:
                cat = ("condition variable (caller not found)" if len(pcs) <= 2 and "condition_variable" in text
                       else "other / unknown")
            cats[cat] += count
        total = sum(cats.values())
        return {c: v / total for c, v in cats.items()} if total else {}

    # ---- the time table
    print()
    print("## Where the time goes (per frame)")
    print()
    print("`% core` = average share of one PS4 core over the run, summed over the group's threads. "
          "`busy` is measured (the threads' CPU clocks); the kinds below it come from the samples "
          "(wall time: waiting threads are sampled too).")
    print()
    print("| Group / kind | % core | ms/frame |")
    print("|---|---:|---:|")
    rows_for_targets = {}
    for g in ["core", "gputhr", "vk", "shader", "hle", "other", "prof"]:
        busy = avg(f"{g}_busy")
        print(f"| **{GROUP_TITLES[g]}: busy** | **{busy:.0f}** | **{busy * ms_per_core_pct:.1f}** |")
        rows_for_targets[(g, "busy")] = busy
        if g in ("core", "gputhr", "vk"):
            split = eden_split(g)
            for k in KINDS:
                v = avg(f"{g}_{k}")
                rows_for_targets[(g, k)] = v
                if v < 0.5:
                    continue
                label = {"jit": "recompiled game code (JIT blocks)", "disp": "JIT dispatcher / exits / thunks",
                         "eden": "emulator code", "lock": "locks", "wait": "waiting (cond. variables, sleep, yield)",
                         "gpuwait": "waiting for the GPU (EOP events)", "sys": "other system calls"}[k]
                print(f"| &nbsp;&nbsp;{label} | {v:.1f} | {v * ms_per_core_pct:.1f} |")
                if k == "eden" and split:
                    for cat, share in sorted(split.items(), key=lambda x: -x[1]):
                        if share * v >= 0.5:
                            rows_for_targets[(g, "eden:" + cat)] = share * v
                            print(f"| &nbsp;&nbsp;&nbsp;&nbsp;{cat} | {share * v:.1f} | {share * v * ms_per_core_pct:.1f} |")
            pre = avg(f"{g}_preempt")
            rows_for_targets[(g, "preempt")] = pre
            if pre >= 0.5:
                print(f"| &nbsp;&nbsp;*ready but not running (preempted, estimate)* | {pre:.1f} | {pre * ms_per_core_pct:.1f} |")
    compile_ms = avg("compile_ms")
    fault_ms = avg("fault_ms")
    print()
    print(f"Timers: JIT compiling {compile_ms:.1f} ms/s ({avg('compiles'):.0f} blocks/s), fastmem faults "
          f"{avg('faults'):.0f}/s costing ~{fault_ms:.2f} ms/s, {avg('pipelines'):.2f} new pipelines/s, "
          f"{avg('svc'):.0f} supervisor calls/s of which {avg('ipc'):.0f} HLE requests.")

    # Per guest core (the busiest one sets the pace).
    per_core = collections.defaultdict(list)
    for r in secs:
        for i, v in enumerate(r.get("cores", "-").split("/")):
            if v not in ("-", ""):
                per_core[i].append(fnum(v))
    if per_core:
        core_avgs = {i: sum(v) / len(v) for i, v in per_core.items()}
        print("Emulated cores busy: " + ", ".join(f"CPUCore_{i} {v:.0f}%" for i, v in sorted(core_avgs.items())) + ".")
    else:
        core_avgs = {}

    # ---- waits
    for g in ["core", "gputhr", "vk"]:
        split = chain_split(g)
        if not split:
            continue
        print()
        print(f"What the {GROUP_TITLES[g]} waited for (call chains of system-library samples): " +
              ", ".join(f"{c} {100 * s:.0f}%" for c, s in sorted(split.items(), key=lambda x: -x[1])[:6]) + ".")

    # ---- placement
    if ft["place"] or ft["coreload"]:
        print()
        print("## Core placement")
        print()
        threads = collections.defaultdict(lambda: {"running": [], "on": collections.Counter(), "prio": None, "aff": None})
        for p in ft["place"]:
            th = threads[p.get("thread", "?")]
            th["running"].append(fnum(p.get("running")))
            th["prio"], th["aff"] = p.get("prio"), p.get("affinity")
            for part in p.get("on", "").split(","):
                if ":" in part:
                    c, s = part.split(":")
                    th["on"][int(c)] += fnum(s)
        print("| Thread | running % | priority | affinity | PS4 cores (share of its running time) |")
        print("|---|---:|---:|---|---|")
        for name, th in sorted(threads.items(), key=lambda x: -sum(x[1]["running"]) / max(1, len(x[1]["running"]))):
            run = sum(th["running"]) / len(th["running"])
            total = sum(th["on"].values()) or 1
            on = ", ".join(f"{c}: {100 * s / total:.0f}%" for c, s in th["on"].most_common(4))
            print(f"| {name} | {run:.0f} | {th['prio']} | {th['aff']} | {on} |")
        if ft["coreload"]:
            print()
            loads = collections.defaultdict(list)
            for cl in ft["coreload"]:
                for c, (v, who) in cl.items():
                    loads[c].append((v, who))
            print("Load per PS4 core (running samples of the named threads, average of the 10 s windows): " +
                  ", ".join(f"cpu{c} {sum(v for v, _ in l) / len(l):.0f}%" for c, l in sorted(loads.items())) + ".")
            crowded = []
            for cl in ft["coreload"]:
                for c, (v, who) in cl.items():
                    heavy = [w for w in who.split(",") if ":" in w and fnum(w.split(":")[1]) >= 20]
                    if v >= 90 and len(heavy) >= 2:
                        crowded.append((c, who))
            if crowded:
                print(f"Crowded cores (>= 90% load with two or more threads at >= 20%) in {len(crowded)} windows, e.g. "
                      f"cpu{crowded[0][0]}: {crowded[0][1]}.")

    # ---- functions
    print()
    print("## Hottest code")
    for g in ["core", "gputhr", "vk", "shader", "hle"]:
        total = sm["total"][g]
        if not total:
            continue
        funcs = collections.Counter()
        jit = collections.Counter()
        for (kind, addr), count in sm["addr"][g].items():
            if kind == "elf":
                funcs[names.get(addr, f"elf {addr:#x}")] += count
            elif kind == "sys<-elf":
                funcs["[system call from] " + names.get(addr, f"elf {addr:#x}")] += count
            elif kind == "jit":
                jit[addr & ~0xFF] += count
        if not funcs and not jit:
            continue
        print()
        print(f"### {GROUP_TITLES[g]} ({total:.0f} samples)")
        print()
        print("| share of the group's samples | function | kind |")
        print("|---:|---|---|")
        for fn, count in funcs.most_common(a.top):
            cat = "wait/lock/syscall" if fn.startswith("[system call") else categorize(fn)
            print(f"| {100 * count / total:.1f}% | `{fn}` | {cat} |")
        kt = sm["kind_total"][g]
        listed_elf = sum(c for (k, _), c in sm["addr"][g].items() if k == "elf")
        if kt.get("eden"):
            print()
            print(f"Emulator code is {100 * kt['eden'] / total:.0f}% of the group's samples; the per-address lists "
                  f"(busiest 16-byte buckets of each window) name {100 * min(1.0, listed_elf / kt['eden']):.0f}% of it "
                  f"(the rest is spread thin; the split above assumes it splits the same way).")
        if jit and kt.get("jit", 0) >= 0.01 * total:
            jit_total = sum(jit.values())
            top = jit.most_common(5)
            print()
            print(f"JIT code is {100 * kt['jit'] / total:.0f}% of the group's samples; the busiest buckets listed in the "
                  f"windows ({100 * jit_total / max(1.0, kt['jit']):.0f}% of the JIT samples) fall into {len(jit)} 256-byte "
                  f"regions, top 5: " + ", ".join(f"{a_:#x} {100 * c / total:.2f}%" for a_, c in top) +
                  ". Thinly spread = the game's own code as a whole is the cost (code generation quality); a few "
                  "hot regions = a loop worth disassembling (jitcode lines in samples.log, or tools/jit-hot-blocks.py "
                  "on the PC).")
    if sm["gfn"]:
        total = sm["total"]["core"]
        print()
        print("### Guest functions on the emulated cores (profile-guest)")
        print()
        for (func, name), count in sm["gfn"].most_common(a.top):
            print(f"- {100 * count / total:.1f}% `{name}` ({func:#x})")

    # ---- targets
    print()
    print("## Likely optimisation targets (most time at stake first)")
    print()
    print("ms/frame here is thread time summed over a group: removing it speeds the game up only as far as it "
          "sits on the thread that sets the pace (usually the busiest emulated core). Re-measure every change "
          "with the same script.")
    print()
    targets = []

    def add(ms, text):
        targets.append((ms, text))

    busiest = max(core_avgs.values()) if core_avgs else 0
    core_jit = rows_for_targets.get(("core", "jit"), 0)
    if busiest >= 85:
        add(core_jit * ms_per_core_pct,
            f"An emulated core is near its limit ({busiest:.0f}% busy): the game's own recompiled code is "
            f"{core_jit:.0f}% core. Gains here come from better code generation for Jaguar (hot blocks: "
            f"scripts/profile-pc.sh with JITDUMP=1, then tools/jit-hot-blocks.py) or guest hot spots "
            f"(profile-guest flag: gfn lines).")
    disp = rows_for_targets.get(("core", "disp"), 0)
    if disp >= 2:
        add(disp * ms_per_core_pct, f"JIT dispatcher / exits {disp:.1f}% core: block linking, the return stack "
                                    f"buffer and fewer returns to the dispatcher.")
    for key, v in rows_for_targets.items():
        g, k = key
        if g == "core" and k.startswith("eden:") and v >= 2 and k[5:] not in ("other", "unnamed"):
            cat = k[5:]
            hint = {"JIT compiler": "compile less (bigger cache, keep code across clears) or faster passes",
                    "fastmem faults": "fewer fastmem fallbacks (blocks that fault repeatedly, see 'jit: fault detail')",
                    "memory slow path": "memory accesses taking the C++ path: map more of guest memory for fastmem",
                    "dynarmic runtime": "block lookup and the dynarmic C++ runtime between blocks",
                    "scheduler / fibers": "guest thread switches (fibers) and the kernel scheduler",
                    "HLE services / IPC": "HLE service requests on the guest cores",
                    "kernel / SVC": "supervisor calls handled on the guest cores",
                    "libc / copies": "memcpy/memset and other copies on the guest cores",
                    "emulated TLS": "thread_local reads through __emutls_get_address"}.get(cat, "look at the functions above")
            add(v * ms_per_core_pct, f"Emulated cores: {cat} {v:.1f}% core - {hint}.")
    lock = rows_for_targets.get(("core", "lock"), 0)
    if lock >= 2:
        add(lock * ms_per_core_pct, f"Emulated cores wait for locks {lock:.1f}% core: lock contention (call chains above).")
    pre = rows_for_targets.get(("core", "preempt"), 0)
    if pre >= 3:
        add(pre * ms_per_core_pct, f"Emulated cores ready but not running ~{pre:.1f}% core: they share PS4 cores with "
                                   f"other threads (placement table; try pin-threads / core7-offload).")
    gbusy = rows_for_targets.get(("gputhr", "busy"), 0)
    if gbusy >= 75:
        sub = [(k[5:], v) for (g, k), v in rows_for_targets.items() if g == "gputhr" and k.startswith("eden:")]
        sub.sort(key=lambda x: -x[1])
        add(gbusy * ms_per_core_pct * 0.5,
            f"The GPU emulation thread is {gbusy:.0f}% busy - close to setting the pace itself; biggest parts: " +
            ", ".join(f"{c} {v:.0f}%" for c, v in sub[:3]) + ".")
    if compile_ms >= 20:
        add(compile_ms / fps if fps else 0, f"JIT compiling {compile_ms:.0f} ms per second (stutter while new code runs).")
    if fault_ms >= 10:
        add(fault_ms / fps if fps else 0, f"Fastmem faults cost ~{fault_ms:.0f} ms per second.")
    sh = rows_for_targets.get(("shader", "busy"), 0)
    if sh >= 20 or avg("pipelines") >= 1:
        add(sh * ms_per_core_pct * 0.2, f"Shader building {sh:.0f}% core, {avg('pipelines'):.1f} new pipelines/s "
                                        f"(stutter; a shader cache from earlier runs helps).")
    if gpu_busy is not None:
        if gpu_busy >= 80:
            add(0.1, f"The PS4 GPU is busy {gpu_busy:.0f}% of the time: GPU-bound scenes (resolution, graphics "
                     f"settings); no room for frame generation.")
    prof = rows_for_targets.get(("prof", "busy"), 0)
    targets.sort(key=lambda x: -x[0])
    if not targets:
        print("Nothing stands out (no group over its threshold).")
    for i, (ms, text) in enumerate(targets, 1):
        print(f"{i}. ~{ms:.1f} ms/frame at stake: {text}")
    print()
    if gpu_busy is not None:
        verdict = ("likely room for frame generation (interpolation costs GPU time per shown frame)" if gpu_busy < 50
                   else "some room - measure frame generation's own cost" if gpu_busy < 75
                   else "little or no room")
        print(f"GPU headroom: busy {gpu_busy:.0f}% -> {verdict}. (gpu_busy counts every submission from the moment "
              f"the command processor starts it until its last work finishes: an upper bound of real shader use.)")
    print(f"Profiler cost: the sampler and watchdog used {prof:.0f}% core; compare the fps with a run without the "
          f"profiler.")


if __name__ == "__main__":
    main()

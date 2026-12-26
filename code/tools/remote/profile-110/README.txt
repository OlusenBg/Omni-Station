Phase 1 (1.1.0) profiling scripts: one game per script, 10 minutes after reaching the game.
Run each with:  tools/remote/ps4remote.sh <ps4-ip> tools/remote/profile-110/<script>.txt <out-dir> 1500
then pull logs/frametime.log, logs/samples.log, logs/boot-trace.log BEFORE the next script (the next
launch with the profiler on truncates frametime.log and samples.log). Report:
  tools/profile-report.py samples.log frametime.log out/eden-cli-v<version>.elf --skip <s> --game <name>
--skip = seconds from the profiler's start (the game's start) to the "-in" screenshot: take the
times of the launch and the screenshot lines in log.txt, add ~30 s for the boot before the first frame.
The button presses are the ones from the 0.9.0 runs (smo4, totk2, dread2, reg14, reg15): TotK, Odyssey
and Dread reach gameplay (standing still); MK8D and Rabbids only reach the title / first menu, so
add the presses for a race / a battle before using them as gameplay numbers.
For the profiler's cost: the same script without "flag profiler-on on", compare the perf: lines.

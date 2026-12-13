"""Link the CLI using the pinned Node build's platform-specific libraries."""
import pathlib
import shlex
import subprocess
import sys

objects, executable = map(pathlib.Path, sys.argv[1:])
command = subprocess.check_output(["ninja", "-t", "commands", "node"], text=True)
args = shlex.split(command.splitlines()[-1])
idx = args.index("obj/src/node.node_main.o")
args[idx:idx + 1] = [str(objects / f) for f in ("main.o", "binding.o", "sieffs.a")]
args[args.index("-o") + 1] = str(executable)
subprocess.run(args + ["-static", "-no-pie"], check=True)

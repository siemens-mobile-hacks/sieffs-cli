import { parseArgs } from "node:util"
import { fail } from "./image"
export const usage: Record<string, string> = {
  info: "[-v]  Show image and drive information",
  ls: "[-lahR1StrF] [PATH]  List directory contents",
  tree: "[-afi] [-L N] [-P GLOB] [--noreport] [PATH]  Show a directory tree",
  stat: "PATH  Show metadata",
  cat: "FILE  Write bytes to stdout",
  pull: "[REMOTE] [LOCAL]  Extract files or directories",
  push: "LOCAL REMOTE  Upload files or directories",
  cp: "[-r] SOURCE DEST  Copy within the image",
  mv: "SOURCE DEST  Rename or move on one drive",
  rm: "[-r] PATH  Remove a file or directory tree",
  mkdir: "[-p] PATH  Create a directory",
  rmdir: "PATH  Remove an empty directory",
  diagnose: "  Report filesystem inconsistencies",
  cleanup: "[PATH]  Remove stale entries recursively",
  format: "DRIVE [--yes]  Erase one partition",
  shell: "  Start an interactive session",
}
const details: Record<string, string> = {
  info: "-v  Include the backend, block size, block count, first offset and ID limit.",
  ls: `-l  Show attributes, size, date and name. Attributes are directory,
    read-only, hidden, system, archive and protected (drhsap).
-a  Include hidden entries and dotfiles.    -h  Use readable sizes.
-1  Print one entry per line.               -F  Mark directories with /.
-R  Recurse.  -S  Sort by size.  -t  Newest first.  -r  Reverse order.`,
  tree: `-a  Include hidden entries.    -L N  Limit depth.    -P GLOB  Match filenames.
-f  Print full paths.          -i    Remove indentation.
--noreport  Omit totals. Combine with -fi for pipelines.`,
  pull: `Always recursive. With no arguments, extract all drives to IMAGE without its extension.
--overwrite    Replace existing local files.
--skip-errors  Continue after errors and report incomplete extraction.`,
  push: `Always recursive. Existing files are replaced. Directories are merged.
Use - for stdin and specify a destination filename.
--no-clobber  Abort the operation if a destination file exists.`,
  cp: "-r  Copy a directory tree.  --no-clobber  Refuse to overwrite files.",
  mv: "Moves stay within one drive. The new name must be available.",
  rm: "-r  Remove a directory and all its contents. Drive roots are protected.",
  mkdir: "-p  Create missing parents and tolerate existing directories.",
  diagnose: "Inspect SGOLD2 and ELKA images without repairing them.",
  cleanup: "With no path, scan all writable drives. Preview changes with --dry-run.",
  format: "Erase a whole SGOLD2 or ELKA drive. Use --yes for non-interactive confirmation.",
  shell: "Type help in the shell. Changes are staged until save FILE or save --in-place.",
}
export const changes = new Set(["push", "cp", "mv", "rm", "mkdir", "rmdir", "cleanup", "format"])
const flag = { type: "boolean" } as const
const str = { type: "string" } as const
const defs = {
  backend: str,
  json: flag,
  quiet: { ...flag, short: "q" },
  verbose: { ...flag, short: "v" },
  color: str,
  "no-progress": flag,
  help: flag,
  version: flag,
  output: { ...str, short: "o" },
  "in-place": flag,
  "dry-run": flag,
  "overwrite-output": flag,
  "no-clobber": flag,
  overwrite: flag,
  "skip-errors": flag,
  yes: flag,
  noreport: flag,
  l: flag,
  h: flag,
  a: flag,
  R: flag,
  "1": flag,
  S: flag,
  t: flag,
  r: flag,
  F: flag,
  f: flag,
  i: flag,
  L: str,
  P: str,
  p: flag,
} as const
export type Options = ReturnType<typeof parse>["o"]
export function parse(args: string[], shell = false) {
  const { values: o, positionals } = parseArgs({ args, options: defs, allowPositionals: true })
  const file = shell ? "" : positionals.shift()
  const cmd = positionals.shift() ?? "info"
  if (shell && o.version) fail("Use sieffs --version outside the shell")
  if (!["auto", "node", "native"].includes(o.backend ?? "auto")) fail("Invalid --backend")
  if (!["auto", "always", "never"].includes(o.color ?? "auto")) fail("Invalid --color")
  if (o.L !== undefined && !/^[1-9]\d*$/.test(o.L)) fail("-L expects a positive depth")
  if (o.h && cmd !== "ls") o.help = true
  if (!o.help && !o.version && (shell || file)) {
    if (!Object.hasOwn(usage, cmd)) fail("Unknown command: " + cmd)
    const flags: Record<string, string> = {
      ls: "l h a R 1 S t r F",
      tree: "a f i L P noreport",
      pull: "overwrite skip-errors",
      push: "no-clobber",
      cp: "r no-clobber",
      rm: "r",
      mkdir: "p",
      format: "yes",
    }
    const allowed = new Set(
      (
        "json quiet verbose color no-progress " +
        (shell ? "" : "backend ") +
        (flags[cmd] ?? "") +
        (changes.has(cmd) && !shell ? " output in-place dry-run overwrite-output" : "")
      ).split(" "),
    )
    for (const opt of Object.keys(o)) if (!allowed.has(opt)) fail("Invalid option for " + cmd + ": " + opt)
    const [min, max] = (
      {
        info: [0, 0],
        ls: [0, 1],
        tree: [0, 1],
        pull: [0, 2],
        push: [2, 2],
        cp: [2, 2],
        mv: [2, 2],
        shell: [0, 0],
        diagnose: [0, 0],
        cleanup: [0, 1],
      } as Record<string, number[]>
    )[cmd] ?? [1, 1]
    if (positionals.length < min || positionals.length > max) fail("Usage: " + cmd + " " + usage[cmd])
    if (changes.has(cmd) && !shell && [o.output, o["in-place"], o["dry-run"]].filter(Boolean).length !== 1)
      fail("Choose exactly one of -o FILE, --in-place or --dry-run")
    if (o["overwrite-output"] && !o.output) fail("--overwrite-output needs -o FILE")
  }
  return { o, file, cmd, args: positionals }
}
export function help(cmd?: string) {
  const selected = cmd && Object.hasOwn(usage, cmd) ? [cmd] : Object.keys(usage)
  console.log("Usage: sieffs IMAGE [command] [options]\n")
  for (const k of selected) {
    const [args, desc] = usage[k].split("  ")
    console.log("  " + k.padEnd(10) + args.padEnd(45) + desc)
  }
  if (cmd && Object.hasOwn(details, cmd)) console.log("\n" + details[cmd])
  console.log(`
Paths     0:/Pictures   /Data/Pictures   /FFS_0/Pictures   A:/Misc
Edits     -o FILE [--overwrite-output] | --in-place | --dry-run
Options   --backend auto|native|node   --json   -q   -v   --no-progress
          --color auto|always|never   --help   --version   --licenses
Shell     sieffs completion bash|zsh|fish
Examples  sieffs phone.bin tree -fi --noreport
          sieffs phone.bin pull 0:/Pictures
          sieffs phone.bin push photo.jpg 0:/Pictures/ -o copy.bin`)
}

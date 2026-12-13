import { completion } from "./completion"
import licenses from "../build/licenses.txt"
import fs from "node:fs"
import path from "node:path"
import { createInterface } from "node:readline"
import { parse as words } from "shell-quote"
import { Image, fail } from "./image"
import { parse, help, usage, changes, type Options } from "./args"
import { pull, mutate, save } from "./files"
import { display } from "./display"

const commands = Object.keys(usage)
const interactive = ["cd", "pwd", "lcd", "lpwd", "lls", "changes", "save", "discard", "help", "exit", "quit"]
function candidates(img: Image, cwd: string, word: string, local = false) {
  if (!local && !word.includes("/") && word.includes(":"))
    return img.meta.drives.map((d) => d.id + ":/").filter((s) => s.startsWith(word))
  const prefix = word.slice(0, word.lastIndexOf("/") + 1)
  if (!local && prefix === "/" && !word.includes(":", 1)) {
    return img.meta.drives
      .flatMap((d) => ["/" + d.name + "/", "/" + d.partition + "/"])
      .filter((c) => c.toLowerCase().startsWith(word.toLowerCase()))
  }
  const choices = local
    ? fs
        .readdirSync(prefix || ".", { withFileTypes: true })
        .map((e) => prefix + e.name + (e.isDirectory() ? "/" : ""))
    : img
        .list(img.resolve(prefix || ".", cwd))
        .map((e) =>
          e.path.split("/").length === 2 ? img.show(e.path) : prefix + e.name + (e.isDirectory ? "/" : ""),
        )
  return choices.filter((c) => c.toLowerCase().startsWith(word.toLowerCase()))
}
function inspect(img: Image, file: string, cmd: string, args: string[], o: Options, cwd = "/") {
  if (cmd === "pull") pull(img, file, img.resolve(args[0] ?? "/", cwd), args[1], o)
  else display(img, cmd, args, o, cwd)
}
function edit(img: Image, cmd: string, args: string[], o: Options, cwd = "/") {
  if (img.meta.platform === "EGOLD_CE")
    console.error("Warning: EGOLD Card-Explorer writes are experimental. Keep a backup.")
  const driver = img.backend === "node" ? "node" : img.preference
  const next = new Image(Buffer.from(img.bytes), driver, true)
  const log = mutate(next, cmd, args, o, cwd)
  const check = new Image(next.finish(), img.preference)
  if (check.backend !== img.backend || check.meta.platform !== img.meta.platform)
    fail("Image verification failed: filesystem layout changed")
  for (const d of img.meta.drives) {
    const verified = check.drive(d.partition)
    if (d.offsets.join() !== verified.offsets.join()) fail("Image verification failed: block map changed")
    check.space(verified)
  }
  return { check, log }
}
function error(e: unknown) {
  console.error("sieffs: " + (e instanceof Error ? e.message : String(e)))
}
async function shell(img: Image, file: string, global: Options) {
  let base = img,
    cwd = "/",
    pending: string[] = []
  const tty = !!(process.stdin.isTTY && process.stdout.isTTY)
  const rl = createInterface({
    input: process.stdin,
    output: process.stdout,
    terminal: tty,
    historySize: 500,
    completer(line: string) {
      const parts = line.split(/\s+/),
        word = parts.pop()!
      try {
        const local =
          ["lcd", "lls", "save"].includes(parts[0]) ||
          (parts[0] === "push" && parts.length === 1) ||
          (parts[0] === "pull" && parts.length === 2)
        const items = parts.length
          ? candidates(img, cwd, word, local)
          : [...commands, ...interactive].filter((s) => s.startsWith(word))
        return [items.map((s) => s.replaceAll(" ", "\\ ")), word]
      } catch {
        return [[], word]
      }
    },
  })
  // Ctrl-D on an empty terminal line follows the same confirmation as exit.
  const onKey = (str: string, key: { ctrl?: boolean; name?: string }) => {
    if (key?.ctrl && key.name === "d" && pending.length && !rl.line) {
      key.ctrl = false
      key.name = "return"
      rl.write(confirm ? "n" : "exit")
    }
  }
  if (tty) process.stdin.prependListener("keypress", onKey)
  const prompt = () => {
    if (tty) {
      rl.setPrompt("sieffs:" + img.show(cwd) + (pending.length ? "*" : "") + "> ")
      rl.prompt()
    }
  }
  let confirm = false
  if (tty) console.log("Use help for commands. Changes stay in memory until save.")
  prompt()
  try {
    for await (const line of rl) {
      try {
        if (confirm) {
          confirm = false
          if (/^y(es)?$/i.test(line)) {
            pending = []
            break
          }
        } else {
          const tokens = words(line, (k) => "$" + k).map((t) =>
            typeof t === "string"
              ? t
              : "op" in t && t.op === "glob"
                ? t.pattern
                : fail("Quote special characters"),
          )
          const [c, a] = tokens
          if (c === "exit" || c === "quit") {
            if (!pending.length) break
            if (!tty) fail("Unsaved changes. Use save or discard")
            confirm = true
            rl.setPrompt("Discard unsaved changes? [y/N] ")
            rl.prompt()
            continue
          } else if (c === "help") {
            help(a)
            console.log("Shell: " + interactive.join(" ") + "\nsave FILE | save --in-place")
          } else if (c === "cd") {
            const p = img.resolve(a ?? "/", cwd)
            if (!img.entry(p).isDirectory) fail("Not a directory")
            cwd = p
          } else if (c === "pwd") console.log(img.show(cwd))
          else if (c === "lcd") process.chdir(a ?? process.env.HOME ?? ".")
          else if (c === "lpwd") console.log(process.cwd())
          else if (c === "lls") console.log(fs.readdirSync(a ?? ".").join("  "))
          else if (c === "changes") console.log(pending.join("\n") || "No pending changes")
          else if (c === "discard") {
            img = base
            pending = []
            cwd = "/"
          } else if (c === "save") {
            if (!a || tokens.length !== 2) fail("Use save FILE or save --in-place")
            file = path.resolve(
              save(file, base.bytes, img.bytes, a === "--in-place" ? { "in-place": true } : { output: a }),
            )
            base = img
            pending = []
            console.error("Saved " + file)
          } else if (c) {
            const { cmd, args, o } = parse(tokens, true)
            if (o.help) help(c)
            else if (cmd === "shell" || (cmd === "push" && args[0] === "-")) fail("Unavailable inside shell")
            else if (changes.has(cmd)) {
              if (cmd === "format" && !o.yes) fail("Use format DRIVE --yes to confirm")
              const { check, log } = edit(img, cmd, args, o, cwd)
              img = check
              pending.push(...log)
              if (!img.stat(cwd)?.isDirectory) cwd = "/"
            } else inspect(img, file, cmd, args, { ...global, ...o }, cwd)
          }
        }
      } catch (e) {
        error(e)
        if (!tty) process.exitCode = 1
      }
      prompt()
    }
  } finally {
    process.stdin.off("keypress", onKey)
    rl.close()
  }
  if (pending.length) fail("Shell closed with unsaved changes. No image was written")
}
async function main(argv: string[]) {
  if (argv[0] === "--licenses") return console.log(licenses)
  if (argv[0] === "completion") return completion(argv[1], commands)
  if (argv[0] === "--complete") {
    const [, image, word = "", cmd, index] = argv
    if ((cmd === "push" && index === "1") || (cmd === "pull" && index === "2")) return
    if (!fs.statSync(image, { throwIfNoEntry: false })?.isFile()) return
    for (const s of candidates(new Image(fs.readFileSync(image), "auto"), "/", word)) console.log(s)
    return
  }
  const { o, file, cmd, args } = parse(argv)
  if (o.version) return console.log("sieffs 0.1.0 · sieffs ce23537+local · node-sie-ffs 5d5966a")
  if (!file || o.help) return help(file && argv.includes(cmd) ? cmd : undefined)
  if (!fs.statSync(file).isFile()) fail("Expected a regular fullflash file: " + file)
  const img = new Image(fs.readFileSync(file), o.backend ?? "auto")
  if (cmd !== "diagnose" && (!o.json || cmd !== "info"))
    for (const w of img.meta.warnings) console.error("Warning: " + w)
  if (cmd === "shell") return shell(img, path.resolve(file), o)
  if (!changes.has(cmd)) return inspect(img, file, cmd, args, o)
  if (cmd === "format" && !o.yes && !o["dry-run"]) {
    if (!process.stdin.isTTY) fail("Formatting erases a partition. Confirm with --yes")
    const rl = createInterface({ input: process.stdin, output: process.stderr })
    const answer = await new Promise<string>((resolve) =>
      rl.question("Erase " + args[0] + "? [y/N] ", resolve),
    )
    rl.close()
    if (!/^y(es)?$/i.test(answer)) fail("Cancelled")
  }
  const { check, log } = edit(img, cmd, args, o)
  const dst = o["dry-run"] ? null : save(file, img.bytes, check.bytes, o)
  if (o.json) console.log(JSON.stringify({ output: dst, changes: log }))
  else if (!o.quiet) {
    if (o.verbose || !dst || log.length < 6) console.error(log.join("\n"))
    console.error(dst ? "Saved " + dst : "Dry run. No image written.")
  }
}
process.stdout.on("error", (err) => {
  if (err.code === "EPIPE") process.exit(0)
  throw err
})
main(process.argv.slice(2)).catch((e) => {
  error(e)
  process.exitCode = 1
})

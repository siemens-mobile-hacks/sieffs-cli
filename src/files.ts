import fs from "node:fs"
import path from "node:path"
import { randomUUID } from "node:crypto"
import { Image, fail, safe, type Entry } from "./image"
import { type Options } from "./args"

export function same(a: string, b: string) {
  const x = fs.statSync(a, { throwIfNoEntry: false }),
    y = fs.statSync(b, { throwIfNoEntry: false })
  return x && y && x.dev === y.dev && x.ino === y.ino
}
// Use a sibling temporary and an exclusive link for no-replace commits.
function atomic(dst: string, data: Buffer, replace: boolean, mode = 0o600) {
  const tmp = path.join(path.dirname(dst), ".sieffs-" + randomUUID())
  const fd = fs.openSync(tmp, "wx", mode)
  try {
    try {
      fs.writeFileSync(fd, data)
      fs.fsyncSync(fd)
    } finally {
      fs.closeSync(fd)
    }
    if (replace) fs.renameSync(tmp, dst)
    else fs.linkSync(tmp, dst)
  } finally {
    fs.rmSync(tmp, { force: true })
  }
}
export function save(source: string, base: Buffer, data: Buffer, o: Options) {
  const inplace = o["in-place"]
  const dst = inplace ? source : o.output!
  if (!inplace && same(source, dst)) fail("Output refers to the source image. Use --in-place")
  if (fs.lstatSync(dst, { throwIfNoEntry: false })?.isSymbolicLink()) fail("Refusing to replace a symlink")
  if (inplace && !fs.readFileSync(source).equals(base))
    fail("Image changed since opening. Save to a new file")
  atomic(dst, data, !!(inplace || o["overwrite-output"]), inplace ? fs.statSync(source).mode & 0o777 : 0o600)
  return dst
}
function progress(o: Options, count: number) {
  if (!o.quiet && !o["no-progress"] && process.stderr.isTTY && count % 20 === 0)
    process.stderr.write("\r" + count + " entries processed\x1b[K")
}
function done(o: Options) {
  if (!o.quiet && !o["no-progress"] && process.stderr.isTTY) process.stderr.write("\r\x1b[K")
}
export function pull(img: Image, source: string, remote: string, local: string | undefined, o: Options) {
  const root = img.entry(remote)
  const name = remote === "/" ? path.parse(source).name : root.name
  let target = local ?? safe(name)
  if (local && remote !== "/" && fs.lstatSync(local, { throwIfNoEntry: false })?.isDirectory())
    target = path.join(local, safe(name))
  const errors: string[] = []
  let count = 0
  function extract(e: Entry, dst: string, depth: number) {
    try {
      if (depth > 128) fail("Excessive directory depth")
      const prev = fs.lstatSync(dst, { throwIfNoEntry: false })
      if (prev?.isSymbolicLink()) fail("Refusing symlink: " + dst)
      if (e.isDirectory) {
        if (prev && !prev.isDirectory()) fail("Not a directory: " + dst)
        if (!prev) fs.mkdirSync(dst)
        for (const child of img.list(e.path)) extract(child, path.join(dst, safe(child.name)), depth + 1)
      } else {
        if (prev && (!prev.isFile() || !o.overwrite || same(dst, source))) fail("Destination exists: " + dst)
        atomic(dst, img.read(e.path), !!o.overwrite)
      }
      if (e.timestamp.getTime()) fs.utimesSync(dst, e.timestamp, e.timestamp)
      progress(o, ++count)
    } catch (err) {
      if (!o["skip-errors"]) throw err
      errors.push(img.show(e.path) + ": " + String(err))
    }
  }
  try {
    extract(root, target, 0)
  } finally {
    done(o)
  }
  if (o.json) console.log(JSON.stringify({ target, count, errors }))
  else if (!o.quiet) console.error("Extracted " + count + " entries to " + target)
  if (errors.length) fail(errors.join("\n") + "\nSkipped " + errors.length + " entries")
}

export function mutate(img: Image, cmd: string, args: string[], o: Options, cwd: string) {
  const changes: string[] = []
  function note(op: string, p: string) {
    changes.push(op + "  " + img.show(p))
    progress(o, changes.length)
  }
  const resolve = (arg: string) => img.resolve(arg, cwd)
  const p = cmd === "push" ? "/" : resolve(args[0] ?? "/")
  function mkdir(dir: string, parents = false) {
    const existing = img.stat(dir)
    if (parents && existing?.isDirectory) return
    if (existing) fail("Already exists: " + img.show(dir))
    if (parents) mkdir(path.dirname(dir), true)
    img.change("mkdir", dir)
    note("A", dir)
  }
  function remove(e: Entry, depth = 0) {
    if (depth > 128) fail("Excessive directory depth")
    if (e.isDirectory) for (const c of img.list(e.path)) remove(c, depth + 1)
    img.change(e.isDirectory ? "rmdir" : "rm", e.path)
    note("D", e.path)
  }
  function transfer(src: string, dst: string, depth = 0) {
    if (depth > 128) fail("Excessive directory depth")
    const local = cmd === "push"
    const st = local && src !== "-" ? fs.lstatSync(src) : undefined
    if (st && !st.isDirectory() && !st.isFile()) fail("Expected a regular file or directory: " + src)
    const dir = local ? !!st?.isDirectory() : img.entry(src).isDirectory
    const prev = img.stat(dst)
    if (dir) {
      if (!local && !o.r) fail("Use cp -r to copy a directory")
      if (!prev) mkdir(dst)
      else if (!prev.isDirectory) fail("Not a directory: " + img.show(dst))
      if (local) {
        for (const n of fs.readdirSync(src)) transfer(path.join(src, n), path.join(dst, safe(n)), depth + 1)
      } else {
        for (const c of img.list(src)) transfer(c.path, path.join(dst, safe(c.name)), depth + 1)
      }
    } else {
      if (prev?.isDirectory) fail("Is a directory: " + img.show(dst))
      if (prev && o["no-clobber"]) fail("Already exists: " + img.show(dst))
      const data = local ? fs.readFileSync(src === "-" ? 0 : src) : img.read(src)
      img.change("write", dst, data)
      note(prev ? "M" : "A", dst)
    }
  }
  try {
    if (cmd === "format" || cmd === "cleanup") {
      changes.push(img.maintenance(cmd, p))
    } else if (cmd === "mkdir") mkdir(p, !!o.p)
    else if (cmd === "rm" || cmd === "rmdir") {
      if (p === "/" || path.dirname(p) === "/") fail("Cannot delete a drive root")
      const e = img.entry(p)
      if (cmd === "rmdir") {
        img.change("rmdir", p)
        note("D", p)
      } else {
        if (e.isDirectory && !o.r) fail("Use rm -r to remove a directory")
        remove(e)
      }
    } else {
      const src = cmd === "push" ? args[0] : p
      let dst = resolve(args[1])
      if (img.stat(dst)?.isDirectory) {
        const name = cmd === "push" ? path.basename(path.resolve(src)) : img.entry(src).name
        if (src === "-") fail("Supply a destination filename for stdin")
        dst = path.join(dst, safe(name))
      } else if (/[\\/]$/.test(args[1])) fail("Destination directory does not exist")
      if (cmd !== "push") {
        const a = src.toUpperCase() + "/",
          b = dst.toUpperCase() + "/"
        if (b.startsWith(a) || a.startsWith(b)) fail("Source and destination overlap")
      }
      if (cmd === "mv") {
        img.change("mv", p, dst)
        note("D", p)
        note("A", dst)
      } else transfer(src, dst)
    }
    return changes
  } finally {
    done(o)
  }
}

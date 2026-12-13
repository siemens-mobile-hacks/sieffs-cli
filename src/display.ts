import { minimatch } from "minimatch"
import { Image, type Entry, fail } from "./image"
import type { Options } from "./args"
import { stdout } from "node:process"

export function human(n: number) {
  let i = 0
  while (n >= 1024 && i < 4) {
    n /= 1024
    i++
  }
  return n.toFixed(i && n < 10 ? 1 : 0) + " KMGT"[i].trim()
}
function capacity(n: number) {
  return (n / 1048576).toFixed(2) + " MiB"
}
function escape(s: string) {
  return s.replace(/[\x00-\x1f\x7f]/g, (c) => "\\x" + c.charCodeAt(0).toString(16).padStart(2, "0"))
}
function attrs(e: Entry) {
  return [e.isDirectory, e.readonly, e.hidden, e.system, e.archive, e.protected]
    .map((v, i) => (v ? "drhsap"[i] : "-"))
    .join("")
}
function date(t: Date) {
  if (!t.getTime()) return "           -"
  const old = Date.now() - t.getTime() > 15778476000 || t.getTime() > Date.now()
  const fmt = t.toTimeString().slice(0, 5)
  return (
    t.toDateString().slice(4, 7) +
    " " +
    String(t.getDate()).padStart(2) +
    " " +
    (old ? " " + t.getFullYear() : fmt)
  )
}
export function display(img: Image, cmd: string, args: string[], o: Options, cwd: string) {
  const json = (x: unknown) => console.log(JSON.stringify(x, null, 2))
  const color =
    o.color === "always" || ((!o.color || o.color === "auto") && stdout.isTTY && !process.env.NO_COLOR)
  const paint = (s: string, dir: boolean) => (color && dir ? "\x1b[1;34m" + s + "\x1b[0m" : s)
  const record = (e: Entry) => ({ ...e, path: img.show(e.path) })
  const { model, platform, drives, warnings } = img.meta
  if (cmd === "info") {
    const rows = drives.map((d) => ({
      drive: d.id + ":",
      name: d.name,
      partition: d.partition,
      ...img.space(d),
      ...(o.verbose
        ? { blockSize: d.blockSize, offsets: d.offsets, scanFirst: d.first, idLimit: d.limit }
        : {}),
    }))
    if (o.json)
      return json({ model, platform, bytes: img.bytes.length, backend: img.backend, drives: rows, warnings })
    console.log(
      [
        model && "Siemens " + model,
        platform,
        (img.bytes.length / 1048576).toLocaleString("en", { maximumFractionDigits: 2 }) + " MiB",
        o.verbose && img.backend,
      ]
        .filter(Boolean)
        .join(" · ") + "\n",
    )
    console.log("Drive  Name       Partition       Capacity         Free   Access")
    for (const r of rows) {
      console.log(
        r.drive.padEnd(6),
        r.name.padEnd(10),
        r.partition.padEnd(12),
        capacity(r.size).padStart(11),
        capacity(r.free).padStart(12),
        " ",
        r.readonly ? "read-only" : platform === "EGOLD_CE" ? "experimental" : "read/write",
      )
      if (r.offsets)
        console.log(
          "       " +
            r.offsets.length +
            " blocks × " +
            r.blockSize +
            " bytes, first offset 0x" +
            r.offsets[r.scanFirst!].toString(16) +
            ", ID limit " +
            (r.idLimit || "n/a"),
        )
    }
    return
  }
  if (cmd === "diagnose") {
    const issues = img.diagnose()
    if (o.json) return json(issues)
    return console.log(issues.join("\n") || "No inconsistencies reported")
  }
  const p = img.resolve(args[0] ?? ".", cwd)
  const e = img.entry(p)
  if (cmd === "cat") {
    stdout.write(img.read(p))
    return
  }
  if (cmd === "stat") {
    if (o.json) return json(record(e))
    return console.log(
      "  File: " +
        img.show(p) +
        "\n  Size: " +
        e.size +
        "\t" +
        (e.isDirectory ? "directory" : "regular file") +
        "\n  Attr: " +
        attrs(e) +
        "\nModify: " +
        (e.timestamp.getTime() ? e.timestamp.toISOString() : "-"),
    )
  }
  const label = (x: Entry) => (x.path.split("/").length === 2 ? img.show(x.path) : x.name)
  const list = (dir: string) =>
    img
      .list(dir)
      .filter((x) => o.a || (!x.hidden && !x.name.startsWith(".")))
      .sort((a, b) => {
        const n =
          (o.S ? b.size - a.size : o.t ? +b.timestamp - +a.timestamp : 0) || label(a).localeCompare(label(b))
        return o.r ? -n : n
      })
  const output: Entry[] = []
  if (cmd === "tree") {
    const lines: string[] = []
    let dirs = 0,
      files = 0
    function walk(x: Entry, depth: number, prefix: string, last: boolean) {
      if (depth > 128) fail("Excessive directory depth")
      const name = depth && !o.f ? label(x) : img.show(x.path)
      lines.push(
        (o.i || !depth ? "" : prefix + (last ? "└── " : "├── ")) + paint(escape(name), x.isDirectory),
      )
      output.push(x)
      if (depth) x.isDirectory ? dirs++ : files++
      if (!x.isDirectory || depth >= Number(o.L ?? Infinity)) return
      const children = list(x.path).filter(
        (c) => c.isDirectory || !o.P || minimatch(c.name, o.P, { dot: true }),
      )
      children.forEach((c, i) =>
        walk(c, depth + 1, prefix + (depth ? (last ? "    " : "│   ") : ""), i === children.length - 1),
      )
    }
    walk(e, 0, "", true)
    if (o.json) return json(output.map(record))
    console.log(lines.join("\n"))
    if (!o.noreport)
      console.log(
        "\n" +
          dirs +
          " " +
          (dirs === 1 ? "directory" : "directories") +
          ", " +
          files +
          " file" +
          (files === 1 ? "" : "s"),
      )
    return
  }
  function render(x: Entry, depth = 0) {
    if (depth > 128) fail("Excessive directory depth")
    const rows = x.isDirectory ? list(x.path) : [x]
    output.push(...rows)
    if (!o.json) {
      if (o.R && x.isDirectory) console.log((depth ? "\n" : "") + img.show(x.path) + ":")
      const names = rows.map(
        (r) =>
          (stdout.isTTY ? escape(label(r)) : label(r)) +
          (o.F && r.isDirectory && !label(r).endsWith("/") ? "/" : ""),
      )
      const size = (r: Entry) => (o.h ? human(r.size) : String(r.size))
      const w = rows.reduce((a, r) => Math.max(a, size(r).length), 1)
      const col = names.reduce((a, n) => Math.max(a, n.length + 2), 1)
      const count = o.l || o["1"] || !stdout.isTTY ? 1 : Math.max(1, Math.floor(stdout.columns / col))
      const height = Math.ceil(rows.length / count)
      for (let i = 0; i < height; i++) {
        const line = []
        for (let j = i; j < rows.length; j += height) {
          const r = rows[j]
          const n = paint(names[j], r.isDirectory)
          line.push(
            o.l
              ? [attrs(r), size(r).padStart(w), date(r.timestamp), n].join(" ")
              : n + (j + height < rows.length ? " ".repeat(col - names[j].length) : ""),
          )
        }
        console.log(line.join(""))
      }
    }
    if (o.R) for (const r of rows) if (r.isDirectory) render(r, depth + 1)
  }
  render(e)
  if (o.json) json(output.map(record))
}

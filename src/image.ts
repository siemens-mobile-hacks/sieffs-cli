declare const SIEFFS_EMBEDDED: boolean
import path from "node:path"
import { FFS, type FFSEntry } from "../vendor/node-sie-ffs/src/index"
import { detect } from "../vendor/node-sie-ffs/src/fullflash/detector"
import { findPartitions } from "../vendor/node-sie-ffs/src/fullflash/partitions"
import { driveIdLimit, driveOrder } from "../vendor/node-sie-ffs/src/fullflash/disks"
import { Log } from "../vendor/node-sie-ffs/src/log"

interface Native {
  run(op: "list", p: string): string[]
  run(op: "stat", p: string): { name: string; size: number; time: number; attr: number } | undefined
  run(op: "read", p: string): Buffer
  run(op: "space", p: string): { size: number; free: number; readonly: boolean }
  run(op: string, p: string, arg?: string | Buffer): void
}
const binding: { Mount: new (data: Buffer, opts: object) => Native } =
  typeof SIEFFS_EMBEDDED !== "undefined"
    ? (process as any)._linkedBinding("sieffs")
    : require("./sieffs.node")

export type Entry = FFSEntry
export interface Drive {
  id: string
  name: string
  partition: string
  blockSize: number
  offsets: number[]
  first: number
  limit: number
}
export function fail(message: string): never {
  throw new Error(message)
}
export function safe(name: string) {
  if (!name || name === "." || name === ".." || /[\\/\0]/.test(name))
    fail("Invalid entry name: " + JSON.stringify(name))
  return name
}
export function discover(image: Buffer) {
  if (image.length < 16) fail("Truncated or empty fullflash")
  const prefix = image.toString("latin1", 0, 3) === "FBK" ? 16 : 0
  const bytes = new Uint8Array(image.buffer, image.byteOffset + prefix, image.length - prefix)
  const { model, platform: guess, sl75 } = detect(bytes)
  if (!guess) fail("Unknown fullflash platform")
  const log = new Log()
  const { platform, partitions } = findPartitions(bytes, guess, sl75, log)
  const old = platform.startsWith("EGOLD")
  const modern = platform.startsWith("SGOLD2")
  const drives = partitions
    .sort((a, b) => driveOrder(platform, a.name) - driveOrder(platform, b.name))
    .map(({ name: partition, blocks }): Drive => {
      safe(partition)
      const index = driveOrder(platform, partition)
      const id = old
        ? (({ FFS: "A", LBA_FS: "A", FFS_B: "B", FFS_C: "3" } as Record<string, string>)[partition] ??
          partition)
        : index < 3
          ? String(index)
          : partition
      const name = old ? (id === "3" ? partition : id) : (["Data", "Cache", "Config"][index] ?? partition)
      const offsets = blocks.map((b) => b.addr + prefix).sort((a, b) => a - b)
      const blockSize = blocks.every((b) => b.size === blocks[0].size) ? blocks[0].size : 0
      const limit = modern ? (driveIdLimit(bytes, partition) ?? [0xc400, 0xc00, 0x1800][index] ?? 0xc00) : 0
      return {
        id,
        name,
        partition,
        offsets,
        first: offsets.indexOf(blocks[0].addr + prefix),
        blockSize,
        limit,
      }
    })
  // The pinned partition scanner omits out-of-bounds blocks from its map.
  // That partial map can be used to recover files, but not to allocate blocks.
  const incomplete = log.warnings.some((w) => w.endsWith("past the end of the fullflash"))
  return { drives, platform, model, modern, incomplete, warnings: log.warnings }
}
function directory(p: string, name: string): Entry {
  return {
    name,
    path: p,
    isDirectory: true,
    size: 0,
    timestamp: new Date(0),
    readonly: false,
    hidden: false,
    system: false,
    archive: false,
    protected: false,
  }
}
export class Image {
  meta: ReturnType<typeof discover>
  backend: "node" | "native"
  private mounts = new Map<Drive, Native>()
  private js?: FFS
  private writable = new Set<Drive>()
  constructor(
    public bytes: Buffer,
    public preference: string,
    public edit = false,
  ) {
    this.meta = discover(bytes)
    if (this.meta.incomplete && edit) fail("Truncated fullflash: recovery is read-only")
    const supported =
      this.meta.modern && this.meta.drives.every((d) => d.blockSize && /^FFS_[012]$/.test(d.partition))
    if (preference === "native" && !supported)
      fail("Native sieffs does not support this layout. Use --backend node")
    this.backend =
      supported && preference !== "node" && !(preference === "auto" && this.meta.incomplete)
        ? "native"
        : "node"
    if (this.backend === "native" && preference === "auto" && !edit) {
      // Only probe read-only mounts. Never switch drivers after a mutation.
      try {
        for (const d of this.meta.drives) this.mount(d)
      } catch (e) {
        this.mounts.clear()
        this.backend = "node"
        this.meta.warnings.push("Native mount unavailable (" + String(e) + "). Using node-sie-ffs")
      }
    }
    if (this.backend === "node") {
      const js = this.node()
      // A partition table can survive the loss of the root directory. Only
      // advertise roots the loader actually mounted, keeping the warnings.
      this.meta.drives = this.meta.drives.filter((d) => js.stat("/" + d.partition)?.isDirectory)
      if (!this.meta.drives.length) fail("No readable filesystem roots. " + this.meta.warnings.join(". "))
    }
  }
  // Linux and C paths cannot contain NUL. Show the visible symbol for
  // the corresponding read-only entry and fetch its exact bytes through JS.
  private special(p: string) {
    if (!p.includes("␀")) return
    const raw = p.replaceAll("␀", "\0")
    const e = this.node().stat(raw)
    if (!e) return
    if (this.node().stat(p)) fail("Ambiguous NUL escape: " + p)
    return e
  }
  private nodeList(p: string) {
    const seen = new Set<string>()
    return this.node()
      .readDir(p)
      .map((e) => {
        const name = safe(e.name.replaceAll("\0", "␀"))
        if (seen.has(name)) fail("Ambiguous filename: " + name)
        seen.add(name)
        return { ...e, name, path: path.join(p, name) }
      })
  }
  private node() {
    if (!this.js) {
      this.js = FFS.open(this.bytes)
      this.meta.warnings = [...new Set([...this.meta.warnings, ...this.js.warnings])]
    }
    return this.js
  }
  private mount(d: Drive, write = false) {
    if (write && !this.edit) fail("Read-only session")
    if (!this.mounts.has(d) || (write && !this.writable.has(d))) {
      const m = new binding.Mount(this.bytes, {
        ...d,
        elka: +(this.meta.platform === "SGOLD2_ELKA"),
        ro: +!write,
      })
      this.mounts.set(d, m)
      if (write) this.writable.add(d)
    }
    return this.mounts.get(d)!
  }
  drive(alias: string) {
    const key = alias.replace(/:$/, "").toLowerCase()
    return (
      this.meta.drives.find((d) => [d.name, d.id, d.partition].some((a) => a.toLowerCase() === key)) ??
      fail("Unknown drive " + alias + ". Try ls /")
    )
  }
  // Internal paths always start with the actual partition name.
  resolve(input: string, cwd = "/") {
    if (input.includes("\0")) fail("Invalid path")
    const raw = input.replaceAll("\\", "/")
    const abs = raw.replace(/^([^/:]+):\/?/, "/$1/")
    const parts = path.resolve(cwd, abs).split("/").filter(Boolean)
    if (!parts.length) return "/"
    parts[0] = this.drive(parts[0]).partition
    return "/" + parts.join("/")
  }
  split(p: string) {
    const [, root, ...rest] = p.split("/")
    return { d: this.drive(root), sub: "/" + rest.join("/") }
  }
  show(p: string) {
    if (p === "/") return p
    const { d, sub } = this.split(p)
    return d.id + ":" + sub
  }
  space(d: Drive) {
    if (this.backend === "node") {
      const stats = this.node().statfs("/" + d.partition)
      return { ...stats, readonly: stats.readonly || this.meta.incomplete }
    }
    const s = this.mount(d).run("space", "/")
    // Inspection mounts are intentionally read only.
    return {
      size: s.size,
      free: s.free,
      readonly: this.meta.incomplete || (this.writable.has(d) && s.readonly),
    }
  }
  stat(p: string): Entry | undefined {
    if (p === "/") return directory(p, "/")
    const { d, sub } = this.split(p)
    if (sub === "/") return directory(p, d.name)
    const unusual = this.special(p)
    if (unusual) return { ...unusual, name: path.basename(p), path: p }
    if (this.backend === "node") {
      const e = this.node().stat(p)
      return e && { ...e, path: p }
    }
    const s = this.mount(d).run("stat", sub)
    if (!s) return
    const { attr: a, time: t } = s
    return {
      path: p,
      name: s.name,
      size: s.size,
      isDirectory: !!(a & 16),
      timestamp: t
        ? new Date(
            Date.UTC(
              (t >>> 25) + 1980,
              ((t >>> 21) & 15) - 1,
              (t >>> 16) & 31,
              (t >>> 11) & 31,
              (t >>> 5) & 63,
              (t & 31) * 2,
            ),
          )
        : new Date(0),
      readonly: !!(a & 1),
      hidden: !!(a & 2),
      system: !!(a & 4),
      archive: !!(a & 32),
      protected: !!(a & 64),
    }
  }
  entry(p: string) {
    const result = this.stat(p)
    if (result) return result
    let hint = ""
    if (!this.edit) {
      const parent = path.dirname(p)
      if (this.stat(parent)?.isDirectory) hint = ". Try ls " + this.show(parent)
    }
    return fail("No such file or directory: " + this.show(p) + hint)
  }
  list(p: string) {
    if (p === "/") return this.meta.drives.map((d) => directory("/" + d.partition, d.name))
    const { d, sub } = this.split(p)
    if (this.backend === "node") return this.nodeList(p)
    const names = this.mount(d).run("list", sub)
    const entries = names.map((name) => (name ? this.stat(path.join(p, safe(name))) : undefined))
    if (entries.some((e) => !e) || new Set(names).size !== names.length) {
      if (this.edit || this.preference === "native")
        fail("Inaccessible filename in " + this.show(p) + ". Try --backend node")
      return this.nodeList(p)
    }
    return entries as Entry[]
  }
  read(p: string) {
    if (this.entry(p).isDirectory) fail("Is a directory: " + this.show(p))
    const { d, sub } = this.split(p)
    if (this.special(p)) return Buffer.from(this.node().readFile(p.replaceAll("␀", "\0")))
    return this.backend === "node" ? Buffer.from(this.node().readFile(p)) : this.mount(d).run("read", sub)
  }
  change(op: "mkdir" | "rm" | "rmdir" | "mv" | "write", p: string, arg?: Buffer | string) {
    if (this.special(p) || (typeof arg === "string" && this.special(arg))) fail("Escaped names are read-only")
    if (!this.edit || p === "/" || path.dirname(p) === "/") fail("Cannot modify a drive root")
    const { d, sub } = this.split(p)
    if (op === "mv" && this.split(arg as string).d !== d) fail("Cannot move across drives. Use cp")
    if (this.backend === "native") {
      this.mount(d, true).run(op, sub, typeof arg === "string" ? this.split(arg).sub : arg)
    } else {
      const js = this.node()
      if (op === "write") js.writeFile(p, arg as Buffer)
      else if (op === "mkdir") js.mkdir(p)
      else if (op === "mv") js.rename(p, arg as string)
      else js.remove(p)
    }
  }
  diagnose() {
    if (!this.meta.modern) fail("Diagnostics require SGOLD2 or ELKA")
    const js = this.node()
    const issues = [...this.meta.warnings, ...js.diagnose()]
    // The C API reads up to the header size, including zero-filled holes.
    // Compare directory metadata with the JS reader's record chain sizes.
    if (this.backend === "native") {
      const visit = (p: string, depth: number) => {
        if (depth > 128) fail("Excessive directory depth")
        const other = new Map(this.nodeList(p).map((e) => [e.name, e]))
        for (const e of this.list(p)) {
          const j = other.get(e.name)
          other.delete(e.name)
          if (!j) issues.push(this.show(e.path) + " is only visible to sieffs")
          else if (e.isDirectory !== j.isDirectory)
            issues.push(this.show(e.path) + " has conflicting file types")
          else if (e.isDirectory) visit(e.path, depth + 1)
          else if (e.size !== j.size)
            issues.push(
              this.show(e.path) +
                " has a " +
                e.size +
                " byte header size and " +
                j.size +
                " bytes in data records",
            )
        }
        for (const e of other.values()) issues.push(this.show(e.path) + " is only visible to node-sie-ffs")
      }
      for (const d of this.meta.drives) {
        try {
          visit("/" + d.partition, 0)
        } catch (e) {
          issues.push(d.partition + ": " + String(e))
        }
      }
    }
    return [...new Set(issues)]
  }
  maintenance(op: string, p: string) {
    if (!this.edit) fail("Read-only session")
    if (op === "format") {
      if (!this.meta.modern || p === "/" || path.dirname(p) !== "/")
        fail("Format requires one SGOLD2 or ELKA drive root")
      this.node().format(p)
      return "Formatted " + this.show(p)
    }
    return "Removed " + this.node().removeStaleEntries(p) + " stale entries"
  }
  finish() {
    for (const d of this.writable) this.mount(d).run("close", "/")
    return this.js && !this.writable.size ? Buffer.from(this.js.save()) : this.bytes
  }
}

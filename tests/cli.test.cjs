const { test, after } = require("node:test")
const assert = require("node:assert/strict")
const path = require("node:path")
const os = require("node:os")
const fs = require("node:fs")
const { spawnSync } = require("node:child_process")
const bin = process.env.SIEFFS_BIN ? path.resolve(process.env.SIEFFS_BIN) : process.execPath
const prefix = process.env.SIEFFS_BIN ? [] : [path.resolve("build/sieffs.cjs")]
const cwd = fs.mkdtempSync(path.join(os.tmpdir(), "sieffs-"))
after(() => fs.rmSync(cwd, { recursive: true, force: true }))
const { RecordsBuilder, filesystemRecords } = require("../build/synthetic.cjs")
const file = (n) => path.join(cwd, n)
function fixture(platform, options = {}) {
  const part = platform.startsWith("SGOLD2") ? "FFS_0" : "FFS"
  const b = new RecordsBuilder({
    platform,
    blockSize: platform === "SGOLD2_ELKA" || platform === "EGOLD" ? 131072 : 65536,
    size: 8388608,
    partitions: [{ name: part, blocks: 8 }],
  })
  const files = [
    { name: "Pictures", children: [{ name: "Space Cat.jpg", data: Buffer.from([0, 255, 1]) }] },
    { name: "empty", attributes: 2, data: new Uint8Array() },
  ]
  for (const [id, data] of filesystemRecords(platform, files, { chunkSize: 1024, ...options }))
    b.add(part, id, data)
  const name = platform + JSON.stringify(options) + ".bin"
  fs.writeFileSync(file(name), b.build())
  return name
}
function run(args, expected = 0, input = "") {
  const r = spawnSync(bin, [...prefix, ...args], { cwd, input, timeout: 60000 })
  assert.equal(r.status, expected, args.join(" ") + "\n" + r.stderr + "\n" + (r.error || ""))
  return r.stdout
}
const base = fixture("SGOLD2_ELKA")
test("drive aliases, binary reads, flat paths, metadata", () => {
  for (const p of [
    "0:/Pictures",
    "0:\\Pictures",
    "/Data/Pictures",
    "data:/Pictures",
    "FFS_0/Pictures",
    "/ffs_0//./Pictures",
  ]) {
    assert.deepEqual(run([base, "cat", p + "/Space Cat.jpg"]), Buffer.from([0, 255, 1]))
  }
  assert.match(run([base, "tree", "-fi", "--noreport"]).toString(), /^0:\/Pictures\/Space Cat.jpg$/m)
  assert.equal(JSON.parse(run([base, "stat", "0:/empty", "--json"])).size, 0)
  assert.equal(run([base, "cat", "0:/empty"]).length, 0)
  assert.match(run([base, "ls", "-lh", "0:/"]).toString(), /Pictures/)
})
test("uploads, atomic failure, overwrite and independent readers", () => {
  const source = fs.readFileSync(file(base))
  const out = "new.bin"
  run([base, "push", "-", "0:/new", "-o", out], 0, "hello")
  run([out, "push", "-", "0:/new", "--in-place"], 0, "x")
  assert.equal(run([out, "cat", "0:/new", "--backend", "node"]).toString(), "x")
  const before = fs.readFileSync(file(out))
  run([out, "push", "-", "0:/new", "--no-clobber", "--in-place"], 1, "z")
  run([out, "rm", "0:/new"], 1)
  run([out, "rm", "0:/new", "--dry-run"])
  run([out, "rm", "0:/new", "-o", out], 1)
  run([out, "rm", "0:/", "-r", "--in-place"], 1)
  assert.ok(before.equals(fs.readFileSync(file(out))))
  assert.ok(source.equals(fs.readFileSync(file(base))))
})
test("recursive push, pull, copy, rename, deletion, local symlinks", () => {
  fs.mkdirSync(file("folder/Sub"), { recursive: true })
  fs.writeFileSync(file("folder/Sub/тест"), "ok")
  run([base, "push", "folder", "0:/", "-o", "rec.bin"])
  run(["rec.bin", "cp", "-r", "0:/folder", "0:/copy", "--in-place"])
  run(["rec.bin", "mv", "0:/copy", "0:/renamed", "--in-place"])
  run(["rec.bin", "pull", "0:/renamed", "dump"])
  assert.equal(fs.readFileSync(file("dump/Sub/тест"), "utf8"), "ok")
  fs.symlinkSync("dump", file("trap"))
  run(["rec.bin", "pull", "0:/renamed", "trap", "--overwrite"], 1)
  run(["rec.bin", "rm", "0:/folder", "--in-place"], 1)
  run(["rec.bin", "rm", "-r", "0:/folder", "--in-place"])
  run(["rec.bin", "stat", "0:/folder"], 1)
})
test("shell keeps earlier edits after a failed command and discards later ones", () => {
  const out = run(
    [base, "shell"],
    1,
    "cd 0:/\nmkdir -p a/b\nrm absent\nchanges\nsave session.bin\nrmdir a/b\ndiscard\nexit\n",
  )
  assert.match(out.toString(), /0:\/a\/b/)
  run(["session.bin", "stat", "0:/a/b"])
  run([base, "stat", "0:/a/b"], 1)
})
test("diagnostics and maintenance", () => {
  run([base, "diagnose"])
  run([base, "cleanup", "--dry-run"])
  run([base, "format", "0:/", "-o", "blank.bin"], 1)
  run([base, "format", "0:/", "--yes", "-o", "blank.bin"])
  assert.equal(run(["blank.bin", "ls", "0:/"]).length, 0)
})
for (const platform of ["SGOLD2", "SGOLD", "EGOLD_CE", "EGOLD"]) {
  test(platform + " capabilities", () => {
    const f = fixture(platform)
    const info = JSON.parse(run([f, "--json"]))
    assert.equal(info.platform, platform)
    const root = info.drives[0].drive + "/"
    assert.equal(run([f, "cat", root + "Pictures/Space Cat.jpg"]).length, 3)
    run([f, "mkdir", root + "test", "--dry-run"], platform === "EGOLD" ? 1 : 0)
  })
}
test("no partial upload on a later failure or a full volume", () => {
  const f = "atomic.bin"
  fs.copyFileSync(file(base), file(f))
  const original = fs.readFileSync(file(f))
  fs.mkdirSync(file("partial"))
  fs.writeFileSync(file("partial/a"), "new")
  fs.writeFileSync(file("partial/z"), Buffer.alloc(2 * 1024 * 1024))
  run([f, "push", "partial", "0:/", "--in-place"], 1)
  assert.ok(original.equals(fs.readFileSync(file(f))))
  run([f, "stat", "0:/partial"], 1)
})
test("header is preserved, output collisions are explicit and JSON is parseable", () => {
  const prefix = Buffer.from("FBK0123456789abc")
  const wrapped = Buffer.concat([prefix, fs.readFileSync(file(base))])
  fs.writeFileSync(file("header.bin"), wrapped)
  run(["header.bin", "mkdir", "0:/abc", "-o", "modified.bin"])
  assert.deepEqual(fs.readFileSync(file("modified.bin")).subarray(0, 16), prefix)
  run(["header.bin", "mkdir", "0:/def", "-o", "modified.bin"], 1)
  const ls = JSON.parse(run(["modified.bin", "ls", "0:/", "--json", "--backend", "node"]))
  assert.ok(ls.some((e) => e.name === "abc"))
  assert.ok(!ls.some((e) => e.name === "def"))
})
test("full extraction includes hidden and empty files, and keeps local files by default", () => {
  run([base, "pull"])
  const dest = file(path.parse(base).name + "/Data/empty")
  assert.equal(fs.statSync(dest).size, 0)
  fs.writeFileSync(dest, "keep")
  run([base, "pull"], 1)
  assert.equal(fs.readFileSync(dest, "utf8"), "keep")
  run([base, "pull", "--overwrite"])
  assert.equal(fs.statSync(dest).size, 0)
})
test("escaped NUL in directory entry can be extracted with the JS reader", () => {
  const platform = "SGOLD2"
  const builder = new RecordsBuilder({
    platform,
    blockSize: 65536,
    size: 8388608,
    partitions: [{ name: "FFS_0", blocks: 8 }],
  })
  const files = [{ name: Buffer.from("inbox.lst\0", "utf16le"), data: Buffer.from("saved") }]
  for (const [id, data] of filesystemRecords(platform, files, { chunkSize: 1024 }))
    builder.add("FFS_0", id, data)
  fs.writeFileSync(file("nul.bin"), builder.build())
  run(["nul.bin", "pull"])
  assert.equal(fs.readFileSync(file("nul/Data/inbox.lst␀"), "utf8"), "saved")
  assert.equal(run(["nul.bin", "cat", "0:/inbox.lst␀"]).toString(), "saved")
})
test("multi-drive cross-volume copy and root ordering", () => {
  const platform = "SGOLD2_ELKA"
  const parts = ["FFS_2", "FFS_0", "FFS_1"]
  const builder = new RecordsBuilder({
    platform,
    blockSize: 131072,
    size: 8388608,
    partitions: parts.map((name) => ({ name, blocks: 5 })),
  })
  for (const part of parts) {
    const files = part === "FFS_0" ? [{ name: "a", data: Buffer.from("copy") }] : []
    for (const [id, data] of filesystemRecords(platform, files, { chunkSize: 1024 }))
      builder.add(part, id, data)
  }
  fs.writeFileSync(file("multi.bin"), builder.build())
  assert.equal(run(["multi.bin", "ls"]).toString(), "0:/\n1:/\n2:/\n")
  run(["multi.bin", "cp", "0:/a", "1:/", "--in-place"])
  assert.equal(run(["multi.bin", "cat", "1:/a", "--backend", "node"]).toString(), "copy")
  run(["multi.bin", "mv", "0:/a", "2:/", "--in-place"], 1)
})
test("read-only prototype and early Card-Explorer volumes", () => {
  for (const [platform, options] of [
    ["SGOLD", { idOffset: 6000 }],
    ["EGOLD_CE", { egoldVersion: 1 }],
  ]) {
    const f = fixture(platform, options)
    const {
      drives: [d],
    } = JSON.parse(run([f, "info", "--json"]))
    assert.equal(d.readonly, true)
    run([f, "mkdir", d.drive + "/New", "--dry-run"], 1)
  }
})

test("unreadable partition roots are omitted without hiding other drives", () => {
  const platform = "SGOLD"
  const b = new RecordsBuilder({
    platform,
    blockSize: 65536,
    size: 8388608,
    partitions: [
      { name: "FFS", blocks: 6 },
      { name: "FFS_B", blocks: 3 },
    ],
  })
  for (const [id, data] of filesystemRecords(platform, [], { chunkSize: 1024 })) b.add("FFS", id, data)
  fs.writeFileSync(file("missing-root.bin"), b.build())
  const info = JSON.parse(run(["missing-root.bin", "info", "--json"]))
  assert.deepEqual(
    info.drives.map((d) => d.drive),
    ["0:"],
  )
  assert.ok(info.warnings.some((w) => w.includes("FFS_B")))
  run(["missing-root.bin", "pull"])
})

test("diagnose reports a file header larger than the stored data", () => {
  const platform = "SGOLD2"
  const b = new RecordsBuilder({
    platform,
    blockSize: 65536,
    size: 8388608,
    partitions: [{ name: "FFS_0", blocks: 8 }],
  })
  const files = [{ name: "short.bin", data: Buffer.from("abc") }]
  for (const [id, data] of filesystemRecords(platform, files, { chunkSize: 1024 })) {
    if (id === 12) new DataView(data.buffer, data.byteOffset, data.byteLength).setUint32(16, 100, true)
    b.add("FFS_0", id, data)
  }
  fs.writeFileSync(file("short.bin"), b.build())
  const report = JSON.parse(run(["short.bin", "diagnose", "--json"]))
  assert.ok(
    report.some((line) => line.includes("short.bin") && line.includes("100") && line.includes("3 bytes")),
  )
})

test("truncated block maps are recovery-only", () => {
  const { layoutBlocks } = require("../build/synthetic.cjs")
  const layout = {
    platform: "SGOLD2_ELKA",
    blockSize: 131072,
    size: 8388608,
    partitions: [{ name: "FFS_0", blocks: 8 }],
  }
  const end = layoutBlocks(layout, "FFS_0").at(-1).addr
  const cut = fs.readFileSync(file(base)).subarray(0, end)
  fs.writeFileSync(file("cut.bin"), cut)
  const info = JSON.parse(run(["cut.bin", "--json"]))
  assert.equal(info.drives[0].readonly, true)
  run(["cut.bin", "mkdir", "0:/No", "--in-place"], 1)
  assert.ok(fs.readFileSync(file("cut.bin")).equals(cut))
})

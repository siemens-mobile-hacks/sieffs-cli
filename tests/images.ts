// Optional local regression run. Read real dumps, edit independent in-memory
// copies and check all bytes outside the chosen partition.
import fs from "node:fs"
import os from "node:os"
import path from "node:path"
import assert from "node:assert/strict"
import { Image } from "../src/image"

function readCopy(file: string) {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "sieffs-check-"))
  const target = path.join(dir, "image.bin")
  try {
    fs.copyFileSync(file, target, fs.constants.COPYFILE_FICLONE)
    return fs.readFileSync(target)
  } finally {
    fs.rmSync(dir, { recursive: true, force: true })
  }
}

for (const file of process.argv.slice(2)) {
  const bytes = readCopy(file)
  const img = new Image(bytes, "auto")
  const js = new Image(bytes, "node")
  let count = 0
  function visit(p: string) {
    const entries = img.list(p)
    assert.deepEqual(
      entries.map((e) => e.path).sort(),
      js
        .list(p)
        .map((e) => e.path)
        .sort(),
      p,
    )
    for (const entry of entries) {
      if (entry.isDirectory) visit(entry.path)
      else {
        const data = img.read(entry.path)
        assert.equal(data.length, entry.size)
        assert.ok(data.equals(js.read(entry.path)), entry.path)
        count++
      }
    }
  }
  visit("/")
  const drive = img.meta.drives[0]
  const p = "/" + drive.partition + "/sieffs-test.bin"
  if (!img.space(drive).readonly && !img.stat(p)) {
    for (const backend of new Set([img.backend, "node"])) {
      const copy = new Image(Buffer.from(bytes), backend, true)
      const data = Buffer.alloc(5000, 0x37)
      copy.change("write", p, data)
      const next = copy.finish()
      assert.equal(next.length, bytes.length)
      assert.ok(new Image(next, img.backend).read(p).equals(data))
      assert.ok(new Image(next, "node").read(p).equals(data))
      if (drive.blockSize) {
        let from = 0
        for (const off of drive.offsets) {
          assert.ok(next.subarray(from, off).equals(bytes.subarray(from, off)))
          from = off + drive.blockSize
        }
        assert.ok(next.subarray(from).equals(bytes.subarray(from)))
      }
    }
  }
  console.log(img.meta.model, img.meta.platform, count, "files verified")
}

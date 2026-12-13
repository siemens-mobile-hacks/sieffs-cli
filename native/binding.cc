#include <cstring>
#include <ctime>
#include <napi.h>
#include <sieffs.h>
#include <vector>

using namespace Napi;

// A mount owns its work space and pins the fullflash Buffer. The physical
// block map is sorted, scan_first retains firmware scan order on split drives.
class Mount : public ObjectWrap<Mount> {
  ObjectReference owner;
  uint8_t *image;
  std::vector<uint32_t> offsets, keys, values;
  std::vector<sieffs_block_t> blocks;
  std::vector<uint8_t> scratch, piece;
  std::string name;
  sieffs_volume_t volume{};
  sieffs_flash_t flash{};
  sieffs_config_t cfg{};

  static uint8_t *locate(sieffs_flash_t *f, uint32_t off, uint32_t len) {
    auto *m = static_cast<Mount *>(f->ctx);
    auto block = off / f->block_size, pos = off % f->block_size;
    if (block >= f->nblocks || len > f->block_size - pos)
      return nullptr;
    return m->image + m->offsets[block] + pos;
  }
  static int read(sieffs_flash_t *f, uint32_t off, void *dst, uint32_t n) {
    auto *p = locate(f, off, n);
    if (!p)
      return SIEFFS_ERR_IO;
    memcpy(dst, p, n);
    return 0;
  }
  static int program(sieffs_flash_t *f, uint32_t off, const void *src,
                     uint32_t n) {
    auto *p = locate(f, off, n);
    if (!p || static_cast<Mount *>(f->ctx)->cfg.readonly)
      return SIEFFS_ERR_IO;
    auto *q = static_cast<const uint8_t *>(src);
    for (uint32_t i = 0; i < n; i++)
      if ((p[i] & q[i]) != q[i])
        return SIEFFS_ERR_IO;
    memcpy(p, q, n);
    return 0;
  }
  static int erase(sieffs_flash_t *f, uint32_t b) {
    if (b >= f->nblocks || static_cast<Mount *>(f->ctx)->cfg.readonly)
      return SIEFFS_ERR_IO;
    memset(locate(f, b * f->block_size, f->block_size), 255, f->block_size);
    return 0;
  }
  void check(int rc) {
    if (rc >= 0)
      return;
    const char *errors[] = {"",
                            "I/O error",
                            "Invalid path or argument",
                            "No such file or directory",
                            "Already exists",
                            "Not a directory",
                            "Is a directory",
                            "Directory not empty",
                            "No space left",
                            "Read-only filesystem",
                            "Name too long",
                            "Record too large",
                            "Index overflow",
                            "Out of range",
                            "Busy"};
    throw Error::New(Env(), rc >= -14 ? errors[-rc] : "Filesystem error");
  }

public:
  Mount(const CallbackInfo &i) : ObjectWrap(i) {
    auto data = i[0].As<Buffer<uint8_t>>();
    owner = Persistent(data.As<Object>());
    image = data.Data();
    auto options = i[1].As<Object>();
    auto num = [&](const char *k) {
      return options.Get(k).As<Number>().Uint32Value();
    };
    auto map = options.Get("offsets").As<Array>();
    uint32_t size = num("blockSize");
    if (!size || !map.Length() || uint64_t(size) * map.Length() > data.Length())
      throw Error::New(Env(), "Invalid block geometry");
    for (uint32_t b = 0; b < map.Length(); b++) {
      uint32_t off = map.Get(b).As<Number>().Uint32Value();
      if (uint64_t(off) + size > data.Length() ||
          (b && uint64_t(offsets.back()) + size > off))
        throw Error::New(Env(), "Invalid block map");
      offsets.push_back(off);
    }
    flash = {this, read, program, erase, 0, size, map.Length()};
    keys.resize(131072);
    values.resize(keys.size());
    blocks.resize(map.Length());
    scratch.resize(sieffs_scratch_size());
    piece.resize(sieffs_piece_size(4096));
    name = options.Get("partition").As<String>();
    cfg.name = name.c_str();
    cfg.layout = num("elka") ? SIEFFS_LAYOUT_ELKA : SIEFFS_LAYOUT_SGOLD2;
    cfg.index = {keys.data(), values.data(), uint32_t(keys.size())};
    cfg.chunk_size = 4096;
    cfg.blocks = blocks.data();
    cfg.scratch = scratch.data();
    cfg.scratch_size = scratch.size();
    cfg.readonly = num("ro");
    cfg.scan_first = num("first");
    cfg.id_limit = num("limit");
    check(sieffs_mount(&volume, &flash, &cfg));
    if (!sieffs_formatted(&volume))
      throw Error::New(Env(), "Unformatted volume");
  }
  Napi::Value run(const CallbackInfo &i) {
    std::string op = i[0].As<String>(), path = i[1].As<String>();
    auto p = path.c_str();
    auto *v = &volume;
    if (op == "space") {
      uint32_t total, free;
      sieffs_obex_space(v, &total, &free);
      auto o = Object::New(Env());
      o.Set("size", total);
      o.Set("free", free);
      o.Set("readonly", bool(v->readonly));
      return o;
    }
    if (op == "stat") {
      sieffs_stat_t s{};
      int r = sieffs_stat(v, p, &s);
      if (r == SIEFFS_ERR_NOENT)
        return Env().Undefined();
      check(r);
      auto o = Object::New(Env());
      o.Set("name", s.name);
      o.Set("size", s.size);
      o.Set("time", s.time);
      o.Set("attr", s.attributes);
      return o;
    }
    if (op == "list") {
      sieffs_dir_t dir{};
      sieffs_dirent_t e{};
      check(sieffs_opendir(v, p, &dir));
      auto out = Array::New(Env());
      int r;
      while ((r = sieffs_readdir(&dir, &e)) > 0)
        out.Set(out.Length(), e.name);
      check(sieffs_closedir(&dir));
      check(r);
      return out;
    }
    if (op == "read") {
      sieffs_file_t f{};
      check(sieffs_open(v, p, SIEFFS_O_RDONLY, nullptr, &f));
      if (f.size > flash.nblocks * flash.block_size) {
        sieffs_close(&f);
        check(SIEFFS_ERR_RANGE);
      }
      auto data = Buffer<uint8_t>::New(Env(), f.size);
      int n = sieffs_read(&f, data.Data(), f.size);
      int rc = sieffs_close(&f);
      check(n);
      check(rc);
      if (size_t(n) != data.Length())
        check(SIEFFS_ERR_IO);
      return data;
    }
    if (cfg.readonly)
      check(SIEFFS_ERR_ROFS);
    time_t now = time(nullptr);
    auto t = *gmtime(&now);
    sieffs_set_clock(v,
                     sieffs_fat_time(t.tm_year + 1900, t.tm_mon + 1, t.tm_mday,
                                     t.tm_hour, t.tm_min, t.tm_sec));
    if (op == "write") {
      auto data = i[2].As<Buffer<uint8_t>>();
      if (data.Length() > flash.nblocks * flash.block_size)
        check(SIEFFS_ERR_NOSPC);
      sieffs_file_t f{};
      check(sieffs_open(v, p, SIEFFS_O_WRONLY | SIEFFS_O_CREAT | SIEFFS_O_TRUNC,
                        piece.data(), &f));
      int n = sieffs_write(&f, data.Data(), data.Length());
      int rc = sieffs_close(&f);
      check(n);
      check(rc);
      if (size_t(n) != data.Length())
        check(SIEFFS_ERR_NOSPC);
    } else if (op == "mkdir")
      check(sieffs_mkdir(v, p));
    else if (op == "rm")
      check(sieffs_unlink(v, p));
    else if (op == "rmdir")
      check(sieffs_rmdir(v, p));
    else if (op == "mv")
      check(sieffs_rename(v, p, i[2].As<String>().Utf8Value().c_str()));
    else if (op == "close")
      check(sieffs_unmount(v));
    else
      check(SIEFFS_ERR_INVAL);
    return Env().Undefined();
  }
  static Object init(Napi::Env env, Object exports) {
    exports.Set("Mount", DefineClass(env, "Mount",
                                     {InstanceMethod("run", &Mount::run)}));
    return exports;
  }
};

static Napi::Object init(Napi::Env env, Napi::Object exports) {
  return Mount::init(env, exports);
}
NODE_API_MODULE(sieffs, init)

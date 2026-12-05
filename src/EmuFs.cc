/* -*- Mode: C++; tab-width: 8; c-basic-offset: 2; indent-tabs-mode: nil; -*- */

#include "EmuFs.h"

#include <fcntl.h>
#include <syscall.h>
#include <sys/mman.h>
#include <linux/fs.h>

#include <fstream>
#include <sstream>
#include <string>

// muslc defines those, but we want a typedef instead
#if defined(loff_t)
typedef loff_t __musl_loff_t;
#undef loff_t
typedef __musl_loff_t loff_t;
#endif

#include "AddressSpace.h"
#include "ReplaySession.h"
#include "core.h"
#include "kernel_abi.h"
#include "kernel_metadata.h"
#include "log.h"

using namespace std;

#ifndef FALLOC_FL_WRITE_ZEROES
#define FALLOC_FL_WRITE_ZEROES 0x80
#endif

namespace rr {

EmuFile::~EmuFile() {
  LOG(debug) << "    EmuFs::~File(einode:" << inode_ << ")";
  if (!filesystem_path_.empty()) {
    unlink(filesystem_path_.c_str());
  }
  owner.destroyed_file(*this);
}

EmuFile::shr_ptr EmuFile::clone(EmuFs& owner) {
  auto f = EmuFile::create(owner, orig_path.c_str(), device(), inode(), size_);

  // We could try using FICLONE but tmpfs doesn't support that yet so let's just
  // not bother for now.

  // Avoid copying holes.
  vector<uint8_t> buf;
  uint64_t offset = 0;
  while (offset < size_) {
    ssize_t ret = lseek(fd(), offset, SEEK_HOLE);
    if (ret < 0) {
      ret = size_;
    } else {
      if (uint64_t(ret) < offset) {
        FATAL() << "lseek returned hole before requested offset";
      }
    }
    uint64_t hole = ret;
    // Copy data
    while (offset < hole) {
      loff_t off_in = offset;
      loff_t off_out = offset;
      ssize_t ncopied = syscall(NativeArch::copy_file_range, file.get(), &off_in,
                                f->fd().get(), &off_out, hole - offset, 0);
      if (ncopied >= 0) {
        if (ncopied == 0) {
          FATAL() << "Didn't copy anything";
        }
        offset += ncopied;
        continue;
      }

      ssize_t amount = min<uint64_t>(hole - offset, 4*1024*1024);
      buf.resize(amount);
      ret = pread64(fd(), buf.data(), amount, offset);
      if (ret <= 0) {
        FATAL() << "Couldn't read all the data";
      }
      ssize_t written = pwrite_all_fallible(f->fd(), buf.data(), ret, offset);
      if (written < ret) {
        FATAL() << "Couldn't write all the data";
      }
      offset += written;
    }
    if (offset < size_) {
      // Look for the end of the hole, if any
      ret = lseek(fd(), offset, SEEK_DATA);
      if (ret < 0) {
        if (errno != ENXIO) {
          FATAL() << "Couldn't find data";
        }
        break;
      }
      if (uint64_t(ret) <= offset) {
        FATAL() << "Zero sized hole? Got " << ret << " expected " << offset;
      }
      // Skip the hole
      offset = ret;
    }
  }

  return f;
}

string EmuFile::proc_path() const {
  stringstream ss;
  ss << "/proc/" << getpid() << "/fd/" << fd().get();
  return ss.str();
}

void EmuFile::update(dev_t device, ino_t inode, uint64_t size) {
  DEBUG_ASSERT(device_ == device && inode_ == inode);
  ensure_size(size);
}

void EmuFile::ensure_size(uint64_t size) {
  if (size_ < size) {
    resize_shmem_segment(file, size);
    size_ = size;
  }
}

void EmuFile::truncate(uint64_t size) {
  resize_shmem_segment(file, size);
  size_ = size;
}

// Copy |len| bytes within |fd| from offset |from| to offset |to|. The ranges
// may overlap.
static void move_file_data(ScopedFd& fd, uint64_t from, uint64_t to,
                           uint64_t len) {
  vector<uint8_t> buf(1024 * 1024);
  for (uint64_t done = 0; done < len;) {
    uint64_t chunk = min<uint64_t>(buf.size(), len - done);
    // When moving data up, copy from the end so we don't overwrite data we
    // haven't copied yet.
    uint64_t pos = to > from ? len - done - chunk : done;
    if (pread64(fd, buf.data(), chunk, from + pos) != (ssize_t)chunk ||
        pwrite64(fd, buf.data(), chunk, to + pos) != (ssize_t)chunk) {
      FATAL() << "Failed to move data in emulated file";
    }
    done += chunk;
  }
}

static void punch_hole(ScopedFd& fd, uint64_t offset, uint64_t len) {
  if (len && ::fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, offset,
                         len)) {
    FATAL() << "Failed to punch hole in emulated file";
  }
}

void EmuFile::fallocate(int mode, uint64_t offset, uint64_t len) {
  // The EmuFile is on tmpfs, which only supports some of these modes, so
  // emulate the others.
  if (mode & FALLOC_FL_COLLAPSE_RANGE) {
    ensure_size(offset + len);
    move_file_data(file, offset + len, offset, size_ - offset - len);
    truncate(size_ - len);
  } else if (mode & FALLOC_FL_INSERT_RANGE) {
    ensure_size(offset);
    uint64_t old_size = size_;
    truncate(old_size + len);
    move_file_data(file, offset, offset + len, old_size - offset);
    punch_hole(file, offset, len);
  } else {
    if (mode & (FALLOC_FL_PUNCH_HOLE | FALLOC_FL_ZERO_RANGE |
                FALLOC_FL_WRITE_ZEROES)) {
      uint64_t end = min(offset + len, size_);
      if (offset < end) {
        punch_hole(file, offset, end - offset);
      }
    }
    if (!(mode & FALLOC_FL_KEEP_SIZE)) {
      ensure_size(offset + len);
    }
  }
}

std::string make_temp_name(const string& orig_path, dev_t orig_device,
                           ino_t orig_inode)
{
  stringstream name;
  name << "rr-emufs-" << getpid() << "-dev-" << orig_device
       << "-inode-" << orig_inode << "-" << orig_path;
  // The linux man page for memfd_create says the length limit for the name
  // argument is 249 bytes, evidently because it prepends "memfd:" to the
  // parameter before using it.
  return name.str().substr(0, 249);
}

/*static*/ EmuFile::shr_ptr EmuFile::create(EmuFs& owner,
                                            const string& orig_path,
                                            dev_t orig_device, ino_t orig_inode,
                                            uint64_t orig_file_size) {
  string real_name = make_temp_name(orig_path, orig_device, orig_inode);
  string filesystem_name;
  ScopedFd fd;
  if (owner.expose_files()) {
    fd = open_tmpfs_file(real_name, filesystem_name);
  } else {
    fd = open_memory_file(real_name);
  }
  if (!fd.is_open()) {
    FATAL() << "Failed to create shmem segment for " << real_name;
  }
  resize_shmem_segment(fd, orig_file_size);

  shr_ptr f(new EmuFile(owner, std::move(fd), orig_path, real_name,
                        filesystem_name, orig_device,
                        orig_inode, orig_file_size));

  LOG(debug) << "created emulated file for " << orig_path << " as "
             << real_name;
  return f;
}

EmuFile::EmuFile(EmuFs& owner, ScopedFd&& fd, const string& orig_path,
                 const string& real_path, const string& filesystem_path,
                dev_t orig_device, ino_t orig_inode,
                 uint64_t orig_file_size)
    : orig_path(orig_path),
      tmp_path(real_path),
      filesystem_path_(filesystem_path),
      file(std::move(fd)),
      owner(owner),
      size_(orig_file_size),
      device_(orig_device),
      inode_(orig_inode) {}

EmuFile::shr_ptr EmuFs::at(const KernelMapping& recorded_map) const {
  return files.at(FileId(recorded_map)).lock();
}

bool EmuFs::has_file_for(const KernelMapping& recorded_map) const {
  return files.find(FileId(recorded_map)) != files.end();
}

EmuFile::shr_ptr EmuFs::clone_file(EmuFile::shr_ptr file) {
  DEBUG_ASSERT(file);
  auto c = file->clone(*this);
  files[FileId(*file)] = c;
  return c;
}

EmuFile::shr_ptr EmuFs::get_or_create(const KernelMapping& recorded_km) {
  FileId id(recorded_km);
  auto it = files.find(id);
  uint64_t min_file_size =
    recorded_km.file_offset_bytes() + recorded_km.size();
  if (it != files.end()) {
    it->second.lock()->update(recorded_km.device(), recorded_km.inode(),
                              min_file_size);
    return it->second.lock();
  }
  auto vf = EmuFile::create(*this, recorded_km.fsname(), recorded_km.device(),
                            recorded_km.inode(), min_file_size);
  files[id] = vf;
  return vf;
}

EmuFile::shr_ptr EmuFs::find(dev_t device, ino_t inode) {
  FileId id(device, inode);
  auto it = files.find(id);
  if (it == files.end()) {
    return EmuFile::shr_ptr();
  }
  return it->second.lock();
}

void EmuFs::log() const {
  LOG(error) << "EmuFs " << this << " with " << files.size() << " files:";
  for (auto& kv : files) {
    auto file = kv.second.lock();
    LOG(error) << "  " << file->emu_path();
  }
}

/*static*/ EmuFs::shr_ptr EmuFs::create() { return shr_ptr(new EmuFs()); }

EmuFs::EmuFs() : expose_files_(false) {}

FileId::FileId(const KernelMapping& recorded_map)
    : device(recorded_map.device()), inode(recorded_map.inode()) {}

FileId::FileId(const EmuFile& emu_file)
    : device(emu_file.device()), inode(emu_file.inode()) {}

} // namespace rr

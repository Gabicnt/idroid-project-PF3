// SPDX-License-Identifier: GPL-3.0-or-later

// Kernel-object MIG services: messages sent to the task, host and thread ports are
// requests to the kernel. P1 answers them synchronously inside mach_msg (the reply is
// written into the caller's receive buffer).
#pragma once
#include <cstdint>
#include <vector>

#include "trap.h"

namespace idroid::mig {

enum class Kobj : uint8_t { kNone, kTask, kHost, kHostPriv, kThread, kClock, kSemaphore, kIoMain, kMemEntry, kIoObject, kIoIterator, kIoConnect, kFileport, kIoSurface, kVoucher, kWorkInterval, kIoInterest };

// Identifies a port name as a kernel object of this process (0: not one).
Kobj kobject(uint32_t name);

struct Request {
  uint32_t bits, size, remote, local, voucher, id;
  const uint8_t* body;  // after the 24-byte header
  // Filled by parse(): inline data after the descriptors and the NDR record, and the
  // port names carried by port descriptors (in order). data_size is the number of
  // inline-data bytes available (body length minus descriptors minus the 8-byte NDR;
  // 0 when the message carries no NDR — a bare header for a routine with no
  // input arguments); arg() never reads past it (#19).
  uint64_t kobj_data = 0;  // the destination kernel object's data (task index, ...)
  uint32_t sender_pid = 0;  // filled by mach_msg: the guest pid that sent the request
  const uint8_t* data = nullptr;
  uint32_t data_size = 0;
  uint32_t nports = 0;
  uint32_t ports[8] = {};
};

// Locates the inline data and the port descriptors of a request. Returns false
// (and leaves data null) when the message is too short or malformed: a
// descriptor runs past the end of the message (#19). A missing NDR record is
// NOT malformed: a routine with no input arguments sends a bare 24-byte
// header, and parse() then gives it empty inline data (data = end,
// data_size = 0), as upstream does — arg() reads zero and min_inline still
// rejects a short message for a routine that reads arguments. The size comes
// from rq.size, which mach_msg sets from the validated send size.
bool parse(Request& rq);

// A reply other modules describe: simple (ret + payload) when ret != 0 or there are no
// descriptors; otherwise complex (port descriptors, then an OOL descriptor, then NDR +
// payload when the payload is not empty).
struct ReplySpec {
  int32_t ret = 0;
  std::vector<uint32_t> ports;  // names in the caller's space
  uint32_t port_disposition = 17;  // MOVE_SEND
  uint64_t reply_notifier = 0;  // initial notifier right for the reply's first port descriptor
  const void* ool = nullptr;
  uint32_t ool_len = 0;
  bool has_ool = false;
  std::vector<uint8_t> payload;
  void u32(uint32_t v) { append(&v, 4); }
  void u64(uint64_t v) { append(&v, 8); }
  void append(const void* p, size_t n) {
    auto* b = static_cast<const uint8_t*>(p);
    payload.insert(payload.end(), b, b + n);
  }
  void pad() { while (payload.size() & 3) payload.push_back(0); }
  // MIG c_string[*:N] / array[*:N] of char outputs.
  void cstr(const char* s, size_t n) { u32(0); u32(static_cast<uint32_t>(n)); append(s, n); pad(); }
  void inband(const void* p, uint32_t n) { u32(n); append(p, n); pad(); }
};

// Builds the reply for a kernel-object request into out (capacity cap). Returns
// the MACH_MSG return code for the receive side (0 on success) and the reply size.
// Answers a request parse() already located (the caller runs parse() first).
// A request shorter than its routine's minimum inline size gets a
// MIG_BAD_ARGUMENTS reply, not a handler reading past the buffer — and so does
// one parse() rejected (data null): the message was delivered, so the MIG
// server answers the rejection instead of failing the send.
// reply_notifier receives the initial notifier right for the reply's first
// port descriptor (0 when the reply carries none).
uint64_t serve(trap::Ctx& c, Kobj kind, const Request& rq, uint8_t* out, uint32_t cap,
               uint32_t* out_size, uint64_t* reply_notifier);

}  // namespace idroid::mig

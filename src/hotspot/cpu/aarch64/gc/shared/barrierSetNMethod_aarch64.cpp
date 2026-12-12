/*
 * Copyright (c) 2018, 2026, Oracle and/or its affiliates. All rights reserved.
 * DO NOT ALTER OR REMOVE COPYRIGHT NOTICES OR THIS FILE HEADER.
 *
 * This code is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License version 2 only, as
 * published by the Free Software Foundation.
 *
 * This code is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License
 * version 2 for more details (a copy is included in the LICENSE file that
 * accompanied this code).
 *
 * You should have received a copy of the GNU General Public License version
 * 2 along with this work; if not, write to the Free Software Foundation,
 * Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301 USA.
 *
 * Please contact Oracle, 500 Oracle Parkway, Redwood Shores, CA 94065 USA
 * or visit www.oracle.com if you need additional information or have any
 * questions.
 *
 */

#include "asm/macroAssembler.hpp"
#include "code/codeCache.hpp"
#include "code/nativeInst.hpp"
#include "gc/shared/barrierSet.hpp"
#include "gc/shared/barrierSetAssembler.hpp"
#include "gc/shared/barrierSetNMethod.hpp"
#include "logging/log.hpp"
#include "memory/resourceArea.hpp"
#include "runtime/atomicAccess.hpp"
#include "runtime/frame.inline.hpp"
#include "runtime/javaThread.hpp"
#include "runtime/registerMap.hpp"
#include "runtime/sharedRuntime.hpp"
#include "utilities/debug.hpp"

// The number of instructions reported by the two methods below should match the
// number of instructions emitted by BarrierSetAssembler::nmethod_entry_barrier()
// for the different compilers and GC-types. Ideally these values should be
// figured out programmatically instead of hard-coded with "magic" values.

static int barrier_slow_path_insns(nmethod* nm) {
  switch (nm->compiler_type()) {
    case CompilerType::compiler_none:
    case CompilerType::compiler_c1:
      // Native wrappers and C1-compiled nmethods store the non-hot part of the
      // barrier inline, and the guard out-of-line
      return 4;
    case CompilerType::compiler_c2:
      // C2-compiled nmethods stores the non-hot part of the barrier and the guard
      // out-of-line
      return 0;
    default:
      ShouldNotReachHere();
  }
}

static int barrier_prelude_inline_insns() {
  BarrierSetAssembler* const bs_asm = BarrierSet::barrier_set()->barrier_set_assembler();
  switch (bs_asm->nmethod_patching_type()) {
  case NMethodPatchingType::stw_instruction_and_data_patch:
    return 4;
  case NMethodPatchingType::conc_instruction_and_data_patch:
    return 10;
  default:
    ShouldNotReachHere();
  }
}

// The offset of the entry barrier relative to where the frame is completed.
//
// If any code changes between the end of the verified entry where the entry
// barrier resides and the completion of the frame, then the verification in
// NativeNMethodEntryBarrier will complain that it has not found the expected
// native instruction. Note that this offset is invariant of PreserveFramePointer.
static int entry_barrier_offset(nmethod* nm) {
  const int insns = barrier_slow_path_insns(nm);
  const int barrier_inline_insns = barrier_prelude_inline_insns();

  return -NativeInstruction::instruction_size * (barrier_inline_insns + insns);
}

static uint32_t* decode_guard_address_from_guard_load_insn(nmethod* nm, address guard_load_insn) {
  uint32_t* const result = reinterpret_cast<uint32_t*>(MacroAssembler::target_addr_for_insn(guard_load_insn));
  assert(nm->insts_contains(reinterpret_cast<address>(result)) ||
         nm->stub_contains(reinterpret_cast<address>(result)),
         "guard must be in nmethod code");
  return result;
}

class NativeNMethodEntryBarrier {
private:
  address   _guard_load_insn;
  uint32_t* _guard;

public:
  NativeNMethodEntryBarrier(nmethod* nm)
    : _guard_load_insn(nullptr),
      _guard(nullptr) {

    // The default entry point has a known address, so we can calculate where
    // the guard load is expected to be
    _guard_load_insn = nm->code_begin() + nm->frame_complete_offset() + entry_barrier_offset(nm);

    assert(NativeInstruction::is_ldrw_gpr_literal_at(_guard_load_insn),
           "nmethod entry barrier did not start with ldrw (literal) as expected. "
           "Addr: " PTR_FORMAT " Code: " UINT32_FORMAT,
           p2i(_guard_load_insn),
           nativeInstruction_at(_guard_load_insn)->encoding());

    _guard = decode_guard_address_from_guard_load_insn(nm, _guard_load_insn);
  }

  uint32_t get_value() {
    return AtomicAccess::load_acquire(_guard);
  }

  void set_value(uint32_t value, uint32_t bit_mask) {
    if (bit_mask == ~uint32_t{0}) {
      AtomicAccess::release_store(_guard, value);
      return;
    }
    assert((value & ~bit_mask) == 0, "trying to set bits outside the mask");
    value &= bit_mask;
    uint32_t old_value = AtomicAccess::load(_guard);
    while (true) {
      // Only bits in the mask are changed
      const uint32_t new_value = value | (old_value & ~bit_mask);
      if (new_value == old_value) break;
      const uint32_t v = AtomicAccess::cmpxchg(_guard, old_value, new_value, memory_order_release);
      if (v == old_value) break;
      old_value = v;
    }
  }
};

/* We're called from an nmethod when we need to deoptimize it. We do
   this by throwing away the nmethod's frame and jumping to the
   ic_miss stub. This looks like there has been an IC miss at the
   entry of the nmethod, so we resolve the call, which will fall back
   to the interpreter if the nmethod has been unloaded. */
void BarrierSetNMethod::deoptimize(nmethod* nm, address* return_address_ptr) {

  typedef struct {
    intptr_t *sp; intptr_t *fp; address lr; address pc;
  } frame_pointers_t;

  frame_pointers_t *new_frame = (frame_pointers_t *)(return_address_ptr - 5);

  JavaThread *thread = JavaThread::current();
  RegisterMap reg_map(thread,
                      RegisterMap::UpdateMap::skip,
                      RegisterMap::ProcessFrames::include,
                      RegisterMap::WalkContinuation::skip);
  frame frame = thread->last_frame();

  assert(frame.is_compiled_frame() || frame.is_native_frame(), "must be");
  assert(frame.cb() == nm, "must be");
  frame = frame.sender(&reg_map);

  LogTarget(Trace, nmethod, barrier) out;
  if (out.is_enabled()) {
    ResourceMark mark;
    log_trace(nmethod, barrier)("deoptimize(nmethod: %s(%p), return_addr: %p, osr: %d, thread: %p(%s), making rsp: %p) -> %p",
                                nm->method()->name_and_sig_as_C_string(),
                                nm, *(address *) return_address_ptr, nm->is_osr_method(), thread,
                                thread->name(), frame.sp(), nm->verified_entry_point());
  }

  new_frame->sp = frame.sp();
  new_frame->fp = frame.fp();
  new_frame->lr = frame.pc();
  new_frame->pc = SharedRuntime::get_handle_wrong_method_stub();
}

void BarrierSetNMethod::set_guard_value(nmethod* nm, int value, int bit_mask) {
  if (!supports_entry_barrier(nm)) {
    return;
  }

  if (value == disarmed_guard_value()) {
    // The patching epoch is incremented before the nmethod is disarmed. Disarming
    // is performed with a release store. In the nmethod entry barrier, the values
    // are read in the opposite order, such that the load of the nmethod guard
    // acquires the patching epoch. This way, the guard is guaranteed to block
    // entries to the nmethod, until it has safely published the requirement for
    // further fencing by mutators, before they are allowed to enter.
    BarrierSetAssembler* bs_asm = BarrierSet::barrier_set()->barrier_set_assembler();
    bs_asm->increment_patching_epoch();
  }

  // Enable WXWrite: the function is called directly from nmethod_entry_barrier
  // stub.
  MACOS_AARCH64_ONLY(ThreadWXEnable wx(WXWrite, Thread::current()));

  NativeNMethodEntryBarrier barrier(nm);
  barrier.set_value(value, bit_mask);
}

int BarrierSetNMethod::guard_value(nmethod* nm) {
  if (!supports_entry_barrier(nm)) {
    return disarmed_guard_value();
  }

  NativeNMethodEntryBarrier barrier(nm);
  return barrier.get_value();
}

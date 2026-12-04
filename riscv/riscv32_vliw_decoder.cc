// Copyright 2023 Google LLC
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     https://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "riscv/riscv32_vliw_decoder.h"

#include <array>
#include <cstdint>
#include <string>

#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/strings/str_cat.h"
#include "mpact/sim/generic/instruction.h"
#include "mpact/sim/generic/program_error.h"
#include "mpact/sim/generic/type_helpers.h"
#include "mpact/sim/util/memory/memory_interface.h"
#include "riscv/riscv32_vliw_decoder.h"
#include "riscv/riscv32_vliw_encoding.h"
#include "riscv/riscv32g_enums.h"
#include "riscv/riscv_register.h"
#include "riscv/riscv_state.h"

namespace mpact {
namespace sim {
namespace riscv {

using ::mpact::sim::generic::operator*;  // NOLINT: is used below (clang error).

namespace {

StarbugPacketHistogram &ExecutedPackets() {
  static StarbugPacketHistogram histogram;
  return histogram;
}

StarbugExecStats &ExecutionStats() {
  static StarbugExecStats stats;
  return stats;
}

bool IsFDiv(int opcode) {
  return opcode == *isa32::OpcodeEnum::kFdivS ||
         opcode == *isa32::OpcodeEnum::kFdivD;
}

bool IsFSqrt(int opcode) {
  return opcode == *isa32::OpcodeEnum::kFsqrtS ||
         opcode == *isa32::OpcodeEnum::kFsqrtD;
}

void NoteScalarOp(int opcode) {
  StarbugExecStats &stats = ExecutionStats();
  stats.scalar_ops++;
  if (IsFDiv(opcode))
    stats.fdiv_ops++;
  else if (IsFSqrt(opcode))
    stats.fsqrt_ops++;
}

// creg 0 is unconditional. creg 1..7 selects x9..x15. The register is sampled
// once; each lane then applies its own sense bit.
uint32_t PredicateValue(RiscVState *state, unsigned creg) {
  auto *reg =
      state->GetRegister<RV32Register>(absl::StrCat("x", 8 + creg)).first;
  return reg->data_buffer()->Get<uint32_t>(0);
}

uint32_t ReadX(RiscVState *state, unsigned regnum) {
  if (regnum == 0) return 0;
  auto *reg =
      state->GetRegister<RV32Register>(absl::StrCat("x", regnum)).first;
  return reg->data_buffer()->Get<uint32_t>(0);
}

// A word load or store in this lane. The address is base + displacement,
// taken from the register file at the start of the packet.
struct PacketMemOp {
  bool is_mem = false;
  unsigned base = 0;
  int32_t disp = 0;
};

PacketMemOp DecodePacketMemOp(uint32_t word) {
  PacketMemOp op;
  if ((word & 0x3) != 0x3) {
    const unsigned quadrant = word & 0x3;
    const unsigned funct3 = (word >> 13) & 0x7;
    // C.LW and C.SW. The immediate is a word offset in bits [6:2].
    if (quadrant == 0x0 && (funct3 == 0x2 || funct3 == 0x6)) {
      const unsigned imm = ((word & (1u << 5)) ? 1u << 6 : 0) |
                           (((word >> 10) & 0x7) << 3) |
                           (((word >> 6) & 0x1) << 2);
      op.is_mem = true;
      op.base = 8 + ((word >> 7) & 0x7);
      op.disp = static_cast<int32_t>(imm);
      return op;
    }
    // C.LWSP. Base is sp. rd == 0 is not this instruction.
    if (quadrant == 0x2 && funct3 == 0x2 && ((word >> 7) & 0x1f) != 0) {
      const unsigned imm = (((word >> 2) & 0x3) << 6) |
                           (((word >> 12) & 0x1) << 5) |
                           (((word >> 4) & 0x7) << 2);
      op.is_mem = true;
      op.base = 2;
      op.disp = static_cast<int32_t>(imm);
      return op;
    }
    // C.SWSP. Base is sp.
    if (quadrant == 0x2 && funct3 == 0x6) {
      const unsigned imm = (((word >> 7) & 0x3) << 6) | (((word >> 9) & 0xf) << 2);
      op.is_mem = true;
      op.base = 2;
      op.disp = static_cast<int32_t>(imm);
      return op;
    }
    return op;
  }
  const unsigned opcode = word & 0x7f;
  const unsigned funct3 = (word >> 12) & 0x7;
  if (funct3 != 0x2) return op;
  const unsigned rs1 = (word >> 15) & 0x1f;
  if (opcode == 0x03) {
    op.is_mem = true;
    op.base = rs1;
    op.disp = static_cast<int32_t>(word) >> 20;
    return op;
  }
  if (opcode == 0x23) {
    const uint32_t imm12 = ((word >> 25) << 5) | ((word >> 7) & 0x1f);
    op.is_mem = true;
    op.base = rs1;
    op.disp = static_cast<int32_t>(imm12 << 20) >> 20;
    return op;
  }
  return op;
}

}  // namespace

StarbugPacketHistogram StarbugExecutedPacketHistogram() {
  return ExecutedPackets();
}

StarbugExecStats StarbugExecutionStats() { return ExecutionStats(); }

void StarbugNoteTopLevelIssue(const generic::Instruction *inst) {
  if (inst == nullptr) return;
  // The packet semantic already counted fired lanes, divider ops, and the
  // bank stall. The header itself is not an operation.
  if (inst->AsString() == "sb2.header") return;
  // A c.li bundle executes its children inside the hint. Count those
  // children. A child that is itself a packet was counted when it ran.
  if (inst->opcode() == *isa32::OpcodeEnum::kCliHint) {
    for (generic::Instruction *child = inst->child(); child != nullptr;
         child = child->next())
      StarbugNoteTopLevelIssue(child);
    return;
  }
  NoteScalarOp(inst->opcode());
}

RiscV32Decoder::RiscV32Decoder(RiscVState* state, util::MemoryInterface* memory)
    : state_(state), memory_(memory) {
  // Get a handle to the internal error in the program error controller.
  decode_error_ = state->program_error_controller()->GetProgramError(
      generic::ProgramErrorController::kInternalErrorName);

  // Need a data buffer to load instructions from memory. Allocate a single
  // buffer that can be reused for each instruction word.
  inst_db_ = state_->db_factory()->Allocate<uint32_t>(1);
  // Allocate the isa factory class, the top level isa decoder instance, and
  // the encoding parser.
  riscv_isa_factory_ = new RV32IsaFactory();
  riscv_isa_ = new isa32::RiscV32GInstructionSet(state, riscv_isa_factory_);
  riscv_encoding_ = new isa32::RiscV32GEncoding(state);
  decode_error_ = state->program_error_controller()->GetProgramError(
      generic::ProgramErrorController::kInternalErrorName);
}

RiscV32Decoder::~RiscV32Decoder() {
  delete riscv_isa_;
  delete riscv_isa_factory_;
  delete riscv_encoding_;
  inst_db_->DecRef();
}

generic::Instruction* RiscV32Decoder::DecodeInstruction(uint64_t address) {
  return DecodeInstructionAt(address, /*allow_packet=*/true);
}

generic::Instruction* RiscV32Decoder::DecodeExecutePacket(uint64_t address,
                                                          uint32_t iword) {
  // creg is bits [31:29]. Sense is bits [28:21], bit 28 for lane 0. The lane
  // mask is bits [15:8], bit 15 for lane 0. Instructions follow in lane order,
  // one per set mask bit, so a hole does not consume an instruction word.
  const unsigned creg = (iword >> 29) & 0x7;
  const unsigned sense = (iword >> 21) & 0xff;
  const unsigned mask = (iword >> 8) & 0xff;
  std::array<bool, 8> test_zero = {};
  unsigned nops = 0;
  for (int bit = 7; bit >= 0; --bit) {
    if ((mask & (1u << bit)) == 0)
      continue;
    test_zero[nops] = (sense & (1u << bit)) != 0;
    ++nops;
  }

  auto *packet = new generic::Instruction(0, state_);
  packet->set_opcode(*isa32::OpcodeEnum::kNone);
  packet->set_address(address);
  packet->SetDisassemblyString("sb2.header");

  uint64_t offset = 4;
  unsigned appended = 0;
  std::array<PacketMemOp, 8> mems = {};
  for (unsigned i = 0; i < nops && i < 8; ++i) {
    generic::Instruction *child =
        DecodeInstructionAt(address + offset, /*allow_packet=*/false);
    packet->AppendChild(child);
    if (child->size() != 0)
      mems[appended] = DecodePacketMemOp(inst_db_->Get<uint32_t>(0));
    ++appended;
    if (child->size() == 0)
      break;
    offset += child->size();
  }
  packet->set_size(offset);

  RiscVState *state = state_;
  packet->set_semantic_function(
      [creg, test_zero, appended, mems, state](generic::Instruction *inst) {
        // Every operation reads its sources, including the predicate, at the
        // start of the cycle. A predicate that fails writes nothing. The
        // header and its operations are one fetch, so the top of the simulator
        // charges one cycle for the packet. A second memory operation on the
        // same bank costs one more cycle.
        const bool unconditional = creg == 0;
        const uint32_t pred =
            unconditional ? 0 : PredicateValue(state, creg);
        bool fire[8] = {};
        for (unsigned i = 0; i < appended && i < 8; ++i) {
          if (unconditional)
            fire[i] = true;
          else
            fire[i] = test_zero[i] ? pred == 0 : pred != 0;
        }
        unsigned bank_count[2] = {};
        for (unsigned i = 0; i < appended && i < 8; ++i) {
          if (!fire[i] || !mems[i].is_mem) continue;
          const uint32_t addr =
              ReadX(state, mems[i].base) + static_cast<uint32_t>(mems[i].disp);
          bank_count[(addr >> 2) & 1]++;
        }
        if (bank_count[0] >= 2 || bank_count[1] >= 2) {
          state->NoteBankStall();
          ExecutionStats().bank_stalls++;
        }
        if (appended >= 1 && appended <= 8)
          ExecutedPackets().width[appended]++;
        generic::Instruction *child = inst->child();
        unsigned i = 0;
        unsigned fired = 0;
        while (child != nullptr && i < appended) {
          if (fire[i]) {
            const int opcode = child->opcode();
            if (IsFDiv(opcode))
              ExecutionStats().fdiv_ops++;
            else if (IsFSqrt(opcode))
              ExecutionStats().fsqrt_ops++;
            child->Execute();
            ++fired;
          }
          child = child->next();
          ++i;
        }
        ExecutionStats().fired_lanes += fired;
        ExecutionStats().packets++;
      });
  return packet;
}

generic::Instruction* RiscV32Decoder::DecodeInstructionAt(uint64_t address,
                                                          bool allow_packet) {
  // First check that the address is aligned properly. If not, create and return
  // an instruction object that will raise an exception.
  if (address & 0x1) {
    auto* inst = new generic::Instruction(0, state_);
    inst->set_size(1);
    inst->SetDisassemblyString("Misaligned instruction address");
    inst->set_opcode(*isa32::OpcodeEnum::kNone);
    inst->set_address(address);
    inst->set_semantic_function([this](generic::Instruction* inst) {
      state_->Trap(/*is_interrupt*/ false, inst->address(),
                   *ExceptionCode::kInstructionAddressMisaligned,
                   inst->address() ^ 0x1, inst);
    });
    return inst;
  }

  // If the address is greater than the max address, return an instruction
  // that will raise an exception.
  if (address > state_->max_physical_address()) {
    auto* inst = new generic::Instruction(0, state_);
    inst->set_size(0);
    inst->SetDisassemblyString("Instruction access fault");
    inst->set_opcode(*isa32::OpcodeEnum::kNone);
    inst->set_address(address);
    inst->set_semantic_function([this](generic::Instruction* inst) {
      state_->Trap(/*is_interrupt*/ false, inst->address(),
                   *ExceptionCode::kInstructionAccessFault, inst->address(),
                   nullptr);
    });
    return inst;
  }

  // Read the instruction word from memory and parse it in the encoding parser.
  memory_->Load(address, inst_db_, nullptr, nullptr);
  uint32_t iword = inst_db_->Get<uint32_t>(0);

  // Custom-0 execute-packet header, major opcode 0001011. The ISA decoder has
  // no encoding for it and would trap. A header plus the operations selected
  // by p0..p2 is one instruction, so the simulator charges one cycle.
  if (allow_packet && (iword & 0x7f) == 0x0b)
    return DecodeExecutePacket(address, iword);

  riscv_encoding_->ParseInstruction(iword);

  // Call the isa decoder to obtain a new instruction object for the instruction
  // word that was parsed above.
  auto* instruction = riscv_isa_->Decode(address, riscv_encoding_);

  // Search for VLIW START Hint Inst
  LOG(INFO) << "opcode detected: " << instruction->opcode() << " name " << isa32::kOpcodeNames[instruction->opcode()];
  if (instruction->opcode() == *isa32::OpcodeEnum::kCliHint) {
    uint32_t vliw_inst = instruction->Source(1)->AsUint32(0);
    LOG(INFO) << "HINT detected. Expecting " << vliw_inst << " VLIW inst.";

    uint64_t offset = 2; // Start offset by 2 bytes of the HINT
    uint8_t instructions_left = vliw_inst;
    while (instructions_left > 0) {
      generic::Instruction *child =
          DecodeInstructionAt(address + offset, /*allow_packet=*/true);
      LOG(INFO) << " -> appending child opcode: " << child->opcode() << " name " << isa32::kOpcodeNames[child->opcode()];
      instruction->AppendChild(child);
      offset += child->size();
      instructions_left--;
    }
    LOG(INFO) << "Resizing parent inst to: " << offset;
    instruction->set_size(offset);
    LOG(INFO) << "Returning parent inst:" << instruction->opcode() << " name " << isa32::kOpcodeNames[instruction->opcode()];
  }
  return instruction;
}

}  // namespace riscv
}  // namespace sim
}  // namespace mpact

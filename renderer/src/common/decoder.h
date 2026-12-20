// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <Zydis/Zydis.h>
#include "common/singleton.h"
#include "common/types.h"

namespace Common {

class DecoderImpl {
public:
    DecoderImpl();
    ~DecoderImpl();

    std::string disassembleInst(ZydisDecodedInstruction& inst, ZydisDecodedOperand* operands,
                                u64 address);
    ZyanStatus decodeInstruction(ZydisDecodedInstruction& inst, ZydisDecodedOperand* operands,
                                 void* data, u64 size = 15);
    /// PERF-SGT-312: decodes the instruction without its operands, which decodeOperands adds from
    /// the same context when needed.
    ZyanStatus decodeInstruction(ZydisDecoderContext& context, ZydisDecodedInstruction& inst,
                                 const void* data, u64 size = 15);
    ZyanStatus decodeOperands(const ZydisDecoderContext& context,
                              const ZydisDecodedInstruction& inst, ZydisDecodedOperand* operands);

private:
    ZydisDecoder m_decoder;
    ZydisFormatter m_formatter;
};

using Decoder = Common::Singleton<DecoderImpl>;

} // namespace Common

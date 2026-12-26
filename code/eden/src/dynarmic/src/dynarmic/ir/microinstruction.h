// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <array>

#include "dynarmic/mcl/intrusive_list.hpp"
#include "common/common_types.h"

#include "dynarmic/ir/value.h"
#include "dynarmic/ir/opcodes.h"

namespace Dynarmic::IR {

enum class Opcode;
enum class Type : u16;

constexpr size_t max_arg_count = 4;

/// A representation of a microinstruction. A single ARM/Thumb instruction may be
/// converted into zero or more microinstructions.
//class Inst final {
class Inst final : public mcl::intrusive_list_node<Inst> {
public:
    explicit Inst(Opcode op) : op(op) {}

    /// @brief Determines if all arguments of this instruction are immediates.
    bool AreAllArgsImmediates() const;

    size_t UseCount() const { return use_count; }
    bool HasUses() const { return use_count > 0; }

    /// Determines if there is a pseudo-operation associated with this instruction.
    inline bool HasAssociatedPseudoOperation() const noexcept {
        return next_pseudoop && !IsAPseudoOperation(op);
    }
    /// Gets a pseudo-operation associated with this instruction.
    Inst* GetAssociatedPseudoOperation(Opcode opcode);

    /// Get the microop this microinstruction represents.
    Opcode GetOpcode() const { return op; }
    /// Get the type this instruction returns.
    inline Type GetType() const;
    /// Get the number of arguments this instruction has.
    inline size_t NumArgs() const noexcept {
        return GetNumArgsOf(op);
    }

    inline Value GetArg(size_t index) const noexcept {
        DEBUG_ASSERT(index < GetNumArgsOf(op));
        DEBUG_ASSERT(!args[index].IsEmpty() || GetArgTypeOf(op, index) == IR::Type::Opaque);
        //DEBUG_ASSERT(index < GetNumArgsOf(op) && "Inst::GetArg: index {} >= number of arguments of {} ({})", index, op, GetNumArgsOf(op));
        //DEBUG_ASSERT(!args[index].IsEmpty() || GetArgTypeOf(op, index) == IR::Type::Opaque && "Inst::GetArg: index {} is empty", index, args[index].GetType());
        return args[index];
    }
    inline void SetArg(size_t index, Value value) noexcept;

    inline void Invalidate() noexcept {
        ClearArgs();
        op = Opcode::Void;
    }
    inline void ClearArgs();

    void ReplaceUsesWith(Value replacement);

    // IR name (i.e. instruction number in block). This is set in the naming pass. Treat 0 as an invalid name.
    // This is used for debugging and fastmem instruction identification.
    void SetName(unsigned value) { name = value; }
    unsigned GetName() const { return name; }

    void Use(const Value& value);
    void UndoUse(const Value& value);

    // TODO: so much padding wasted with mcl::intrusive_node
    // 16 + 1, 24
    Opcode op; //2 (6)
    // Linked list of pseudooperations associated with this instruction.
    Inst* next_pseudoop = nullptr; //8 (14)
    unsigned use_count = 0; //4 (0)
    unsigned name = 0; //4 (4)
    alignas(64) std::array<Value, max_arg_count> args; //16 * 4 = 64 (1 cache line)
};
//static_assert(sizeof(Inst) == 128);

// 1.1.0 (agent AV): the hot Value / Inst queries, inline (they were out-of-line in value.cpp and
// microinstruction.cpp; with no LTO in the PS4 build every IsImmediate/GetType/SetArg was a call,
// ~10% of a block compile). Bodies unchanged.
inline bool Value::IsIdentity() const noexcept {
    if (type == Type::Opaque)
        return inner.inst->GetOpcode() == Opcode::Identity;
    return false;
}

inline bool Value::IsImmediate() const noexcept {
    IR::Type current_type = type;
    IR::Inst const* current_inst = inner.inst;
    while (current_type == Type::Opaque && current_inst->GetOpcode() == Opcode::Identity) {
        Value const& arg = current_inst->GetArg(0);
        current_type = arg.type;
        current_inst = arg.inner.inst;
    }
    return current_type != Type::Opaque;
}

inline Type Value::GetType() const noexcept {
    if (IsIdentity())
        return inner.inst->GetArg(0).GetType();
    if (type == Type::Opaque)
        return inner.inst->GetType();
    return type;
}

inline Inst* Value::GetInst() const {
    ASSERT(type == Type::Opaque);
    return inner.inst;
}

inline Type Inst::GetType() const {
    if (op == Opcode::Identity)
        return args[0].GetType();
    return GetTypeOf(op);
}

inline void Inst::SetArg(size_t index, Value value) noexcept {
    DEBUG_ASSERT(index < GetNumArgsOf(op));
    DEBUG_ASSERT(AreTypesCompatible(value.GetType(), GetArgTypeOf(op, index)));
    if (!args[index].IsImmediate()) {
        UndoUse(args[index]);
    }
    if (!value.IsImmediate()) {
        Use(value);
    }
    args[index] = value;
}

inline void Inst::ClearArgs() {
    for (auto& value : args) {
        if (!value.IsImmediate()) {
            UndoUse(value);
        }
        value = {};
    }
}

}  // namespace Dynarmic::IR

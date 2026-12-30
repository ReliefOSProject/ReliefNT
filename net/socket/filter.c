/* SPDX-License-Identifier: Apache-2.0 */
#include "filter.h"
#include <reliefnt/heap.h>
#include <reliefnt/socket_usercopy.h>
#include <linux/errno.h>
#include <linux/filter.h>

struct socket_filter {
    uint32_t length;
    struct sock_filter code[];
};

_Static_assert(sizeof(struct sock_filter) == 8, "classic BPF instruction ABI");
_Static_assert(sizeof(struct sock_fprog) == 16 &&
               __builtin_offsetof(struct sock_fprog, filter) == 8,
               "native socket filter ABI");

/** @brief Check that a forward BPF jump reaches another instruction.
 * @param index Current instruction index. @param offset Jump displacement.
 * @param length Program instruction count. @return True for an in-range target.
 */
static bool filter_jump_valid(size_t index, uint32_t offset, size_t length)
{
    return index + 1 < length && offset < length - index - 1;
}

/** @brief Check supported classic BPF instructions and initialized scratch memory.
 * @param code Candidate instructions. @param length Number of instructions.
 * @param paths Caller-owned array of length scratch-initialization masks.
 * @return Zero for an admissible program or negative EINVAL.
 */
static int filter_validate(const struct sock_filter *code, size_t length, uint16_t *paths)
{
    __builtin_memset(paths, 0xff, length * sizeof(*paths));
    uint16_t initialized = 0;
    for (size_t i = 0; i < length; ++i) {
        const struct sock_filter *insn = &code[i];
        uint16_t op = insn->code;
        initialized &= paths[i];
        switch (BPF_CLASS(op)) {
        case BPF_LD:
            if (op == (BPF_LD | BPF_W | BPF_IMM) ||
                op == (BPF_LD | BPF_W | BPF_LEN)) break;
            if ((op == (BPF_LD | BPF_W | BPF_ABS) ||
                 op == (BPF_LD | BPF_H | BPF_ABS) ||
                 op == (BPF_LD | BPF_B | BPF_ABS) ||
                 op == (BPF_LD | BPF_W | BPF_IND) ||
                 op == (BPF_LD | BPF_H | BPF_IND) ||
                 op == (BPF_LD | BPF_B | BPF_IND)) && (int32_t)insn->k >= 0)
                break;
            if (op == (BPF_LD | BPF_MEM) && insn->k < BPF_MEMWORDS &&
                (initialized & (1u << insn->k))) break;
            return -LINUX_EINVAL;
        case BPF_LDX:
            if (op == (BPF_LDX | BPF_W | BPF_IMM) ||
                op == (BPF_LDX | BPF_W | BPF_LEN) ||
                (op == (BPF_LDX | BPF_B | BPF_MSH) && (int32_t)insn->k >= 0) ||
                (op == (BPF_LDX | BPF_MEM) && insn->k < BPF_MEMWORDS &&
                 (initialized & (1u << insn->k)))) break;
            return -LINUX_EINVAL;
        case BPF_ST:
        case BPF_STX:
            if (op != BPF_CLASS(op) || insn->k >= BPF_MEMWORDS) return -LINUX_EINVAL;
            initialized |= (uint16_t)(1u << insn->k);
            break;
        case BPF_ALU: {
            uint16_t operation = BPF_OP(op);
            if (op == (BPF_ALU | BPF_NEG)) break;
            if (op != (BPF_ALU | operation | BPF_SRC(op))) return -LINUX_EINVAL;
            if (operation != BPF_ADD && operation != BPF_SUB && operation != BPF_MUL &&
                operation != BPF_DIV && operation != BPF_MOD && operation != BPF_OR &&
                operation != BPF_AND && operation != BPF_LSH && operation != BPF_RSH &&
                operation != BPF_XOR) return -LINUX_EINVAL;
            if (BPF_SRC(op) == BPF_K &&
                (((operation == BPF_DIV || operation == BPF_MOD) && !insn->k) ||
                 ((operation == BPF_LSH || operation == BPF_RSH) && insn->k >= 32)))
                return -LINUX_EINVAL;
            break;
        }
        case BPF_JMP: {
            uint16_t operation = BPF_OP(op);
            if (op == (BPF_JMP | BPF_JA)) {
                if (!filter_jump_valid(i, insn->k, length)) return -LINUX_EINVAL;
                paths[i + 1 + insn->k] &= initialized;
            } else {
                if (op != (BPF_JMP | operation | BPF_SRC(op)) ||
                    (operation != BPF_JEQ && operation != BPF_JGT &&
                     operation != BPF_JGE && operation != BPF_JSET) ||
                    !filter_jump_valid(i, insn->jt, length) ||
                    !filter_jump_valid(i, insn->jf, length)) return -LINUX_EINVAL;
                paths[i + 1 + insn->jt] &= initialized;
                paths[i + 1 + insn->jf] &= initialized;
            }
            initialized = UINT16_MAX;
            break;
        }
        case BPF_RET:
            if (op != (BPF_RET | BPF_K) && op != (BPF_RET | BPF_A))
                return -LINUX_EINVAL;
            initialized = UINT16_MAX;
            break;
        case BPF_MISC:
            if (op != (BPF_MISC | BPF_TAX) && op != (BPF_MISC | BPF_TXA))
                return -LINUX_EINVAL;
            break;
        default:
            return -LINUX_EINVAL;
        }
    }
    uint16_t last = code[length - 1].code;
    return last == (BPF_RET | BPF_K) || last == (BPF_RET | BPF_A) ? 0 : -LINUX_EINVAL;
}

/** @brief Import and verify a native filter without publishing partial state.
 * @param task Current task. @param address User sock_fprog address.
 * @param length Socket option length. @param result Receives ownership on success.
 * @return Zero, Linux errno or a private usercopy retry result.
 */
int socket_filter_import(struct task_struct *task, uint64_t address, uint64_t length,
                         struct socket_filter **result)
{
    if ((int32_t)length != (int32_t)sizeof(struct sock_fprog)) return -LINUX_EINVAL;
    struct sock_fprog program;
    int error = socket_user_import(task, address, &program, sizeof(program));
    if (error) return error;
    if (!program.len || program.len > BPF_MAXINSNS || !program.filter) return -LINUX_EINVAL;

    size_t bytes = program.len * sizeof(struct sock_filter);
    struct socket_filter *filter = kernel_malloc(sizeof(*filter) + bytes);
    uint16_t *paths = filter ? kernel_malloc(program.len * sizeof(*paths)) : NULL;
    if (!paths) {
        kernel_free(filter);
        return -LINUX_ENOMEM;
    }
    filter->length = program.len;
    error = socket_user_import(task, (uintptr_t)program.filter, filter->code, (uint32_t)bytes);
    if (!error) error = filter_validate(filter->code, filter->length, paths);
    kernel_free(paths);
    if (error) {
        kernel_free(filter);
        return error;
    }
    *result = filter;
    return 0;
}

/** @brief Read a network-order integer from a bounded packet offset.
 * @param data Datagram bytes. @param length Datagram length.
 * @param offset Byte offset. @param width Access width, one, two or four.
 * @param value Receives the host-order value. @return True when fully in bounds.
 */
static bool filter_read(const uint8_t *data, uint32_t length, uint32_t offset,
                        uint32_t width, uint32_t *value)
{
    if (offset > length || width > length - offset) return false;
    uint32_t result = 0;
    for (uint32_t i = 0; i < width; ++i) result = (result << 8) | data[offset + i];
    *value = result;
    return true;
}

/** @brief Interpret a verified program and cap its return to the datagram length.
 * @param filter Borrowed filter, or NULL to pass the datagram.
 * @param data Kernel-owned datagram. @param length Byte length.
 * @return Admitted byte length, or zero for a dropped datagram.
 */
uint32_t socket_filter_run(const struct socket_filter *filter, const void *data, uint32_t length)
{
    if (!filter) return length;
    uint32_t accumulator = 0, index = 0, scratch[BPF_MEMWORDS] = {0};
    uint32_t pc = 0;
    const uint8_t *bytes = data;
    while (pc < filter->length) {
        const struct sock_filter *insn = &filter->code[pc];
        uint16_t op = insn->code;
        uint32_t operand = BPF_SRC(op) == BPF_X ? index : insn->k;
        switch (BPF_CLASS(op)) {
        case BPF_LD:
            if (BPF_MODE(op) == BPF_ABS || BPF_MODE(op) == BPF_IND) {
                uint32_t offset = insn->k;
                if (BPF_MODE(op) == BPF_IND) {
                    if (offset > UINT32_MAX - index) return 0;
                    offset += index;
                }
                uint32_t width = BPF_SIZE(op) == BPF_W ? 4 : BPF_SIZE(op) == BPF_H ? 2 : 1;
                if (!filter_read(bytes, length, offset, width, &accumulator)) return 0;
            } else if (BPF_MODE(op) == BPF_MEM) accumulator = scratch[insn->k];
            else if (BPF_MODE(op) == BPF_LEN) accumulator = length;
            else accumulator = insn->k;
            break;
        case BPF_LDX:
            if (BPF_MODE(op) == BPF_MSH) {
                if (!filter_read(bytes, length, insn->k, 1, &index)) return 0;
                index = (index & 15u) << 2;
            } else if (BPF_MODE(op) == BPF_MEM) index = scratch[insn->k];
            else if (BPF_MODE(op) == BPF_LEN) index = length;
            else index = insn->k;
            break;
        case BPF_ST: scratch[insn->k] = accumulator; break;
        case BPF_STX: scratch[insn->k] = index; break;
        case BPF_ALU:
            switch (BPF_OP(op)) {
            case BPF_ADD: accumulator += operand; break;
            case BPF_SUB: accumulator -= operand; break;
            case BPF_MUL: accumulator *= operand; break;
            case BPF_DIV: if (!operand) return 0; accumulator /= operand; break;
            case BPF_MOD: if (!operand) return 0; accumulator %= operand; break;
            case BPF_OR: accumulator |= operand; break;
            case BPF_AND: accumulator &= operand; break;
            case BPF_LSH: accumulator <<= operand & 31u; break;
            case BPF_RSH: accumulator >>= operand & 31u; break;
            case BPF_NEG: accumulator = 0u - accumulator; break;
            case BPF_XOR: accumulator ^= operand; break;
            default: return 0;
            }
            break;
        case BPF_JMP:
            if (op == (BPF_JMP | BPF_JA)) pc += insn->k;
            else {
                bool take;
                switch (BPF_OP(op)) {
                case BPF_JEQ: take = accumulator == operand; break;
                case BPF_JGT: take = accumulator > operand; break;
                case BPF_JGE: take = accumulator >= operand; break;
                case BPF_JSET: take = (accumulator & operand) != 0; break;
                default: return 0;
                }
                pc += take ? insn->jt : insn->jf;
            }
            break;
        case BPF_RET: {
            uint32_t admitted = BPF_RVAL(op) == BPF_A ? accumulator : insn->k;
            return admitted < length ? admitted : length;
        }
        case BPF_MISC:
            if (op == (BPF_MISC | BPF_TAX)) index = accumulator;
            else accumulator = index;
            break;
        default: return 0;
        }
        ++pc;
    }
    return 0;
}

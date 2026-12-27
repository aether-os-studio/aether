#include <aether/bpf.h>

/* Classic BPF has forward jumps, sixteen scratch words and at most 4096
 * instructions. */
static bool valid_instruction(const struct ubpf_instruction *insn, size_t pc,
                              size_t count) {
    uint16_t code = insn->code;
    switch (code) {
    case 0x00:
    case 0x01: /* immediate */
    case 0x80:
    case 0x81: /* length */
    case 0x04:
    case 0x0c:
    case 0x14:
    case 0x1c:
    case 0x24:
    case 0x2c:
    case 0x4c:
    case 0x44:
    case 0x54:
    case 0x5c:
    case 0xa4:
    case 0xac:
    case 0x84:
    case 0x06:
    case 0x16:
    case 0x07:
    case 0x87:
        return true;
    case 0x34:
    case 0x94: /* immediate divide/modulo */
        return insn->value != 0;
    case 0x3c:
    case 0x9c:
        return true;
    case 0x64:
    case 0x74:
        return insn->value < 32;
    case 0x6c:
    case 0x7c:
        return true;
    case 0x20:
    case 0x28:
    case 0x30: /* absolute */
    case 0x40:
    case 0x48:
    case 0x50: /* indirect */
    case 0xb1: /* header size */
        return insn->value <
               UINT32_C(0xfffff000); /* ancillary extensions absent */
    case 0x60:
    case 0x61:
    case 0x02:
    case 0x03:
        return insn->value < 16;
    case 0x05:
        return insn->value < count - pc - 1;
    case 0x15:
    case 0x1d:
    case 0x25:
    case 0x2d:
    case 0x35:
    case 0x3d:
    case 0x45:
    case 0x4d:
        return insn->yes < count - pc - 1 && insn->no < count - pc - 1;
    default:
        return false;
    }
}

bool ubpf_validate(const void *bytes, size_t size) {
    if (bytes == NULL || size == 0 ||
        size % sizeof(struct ubpf_instruction) != 0 ||
        size / sizeof(struct ubpf_instruction) > 4096)
        return false;
    const struct ubpf_instruction *program = bytes;
    size_t count = size / sizeof(*program);
    if (program[count - 1].code != 0x06 && program[count - 1].code != 0x16)
        return false;
    for (size_t pc = 0; pc < count; ++pc)
        if (!valid_instruction(&program[pc], pc, count))
            return false;
    return true;
}

uint32_t ubpf_run(const struct ubpf_instruction *program, size_t count,
                  size_t length, const void *context,
                  bool (*read)(const void *, size_t, void *, size_t)) {
    if (program == NULL)
        return length > UINT32_MAX ? UINT32_MAX : (uint32_t)length;
    uint32_t accumulator = 0, index = 0, scratch[16] = {0};
    for (size_t pc = 0; pc < count; ++pc) {
        const struct ubpf_instruction *insn = &program[pc];
        uint16_t code = insn->code;
        uint32_t operand = (code & 8U) != 0 ? index : insn->value;
        switch (code & 7U) {
        case 0:
        case 1: {
            uint32_t value;
            switch (code & 0xe0U) {
            case 0:
                value = insn->value;
                break;
            case 0x60:
                value = scratch[insn->value];
                break;
            case 0x80:
                value = length > UINT32_MAX ? UINT32_MAX : (uint32_t)length;
                break;
            default: {
                size_t offset = insn->value;
                if ((code & 0xe0U) == 0x40)
                    offset += index;
                uint16_t size =
                    (code & 0x18U) == 0 ? 4U : ((code & 0x18U) == 8 ? 2U : 1U);
                if (offset > length || size > length - offset)
                    return 0;
                uint8_t bytes[4];
                if (!read(context, offset, bytes, size))
                    return 0;
                value = 0;
                for (uint16_t i = 0; i < size; ++i)
                    value = (value << 8) | bytes[i];
                if ((code & 0xe0U) == 0xa0)
                    value = (value & 15U) * 4U;
                break;
            }
            }
            if ((code & 7U) == 0)
                accumulator = value;
            else
                index = value;
            break;
        }
        case 2:
            scratch[insn->value] = accumulator;
            break;
        case 3:
            scratch[insn->value] = index;
            break;
        case 4:
            switch (code & 0xf0U) {
            case 0:
                accumulator += operand;
                break;
            case 0x10:
                accumulator -= operand;
                break;
            case 0x20:
                accumulator *= operand;
                break;
            case 0x30:
                if (operand == 0)
                    return 0;
                accumulator /= operand;
                break;
            case 0x40:
                accumulator |= operand;
                break;
            case 0x50:
                accumulator &= operand;
                break;
            case 0x60:
                accumulator = operand < 32 ? accumulator << operand : 0;
                break;
            case 0x70:
                accumulator = operand < 32 ? accumulator >> operand : 0;
                break;
            case 0x80:
                accumulator = 0U - accumulator;
                break;
            case 0x90:
                if (operand == 0)
                    return 0;
                accumulator %= operand;
                break;
            case 0xa0:
                accumulator ^= operand;
                break;
            default:
                return 0;
            }
            break;
        case 5: {
            bool condition;
            switch (code & 0xf0U) {
            case 0:
                pc += insn->value;
                continue;
            case 0x10:
                condition = accumulator == operand;
                break;
            case 0x20:
                condition = accumulator > operand;
                break;
            case 0x30:
                condition = accumulator >= operand;
                break;
            case 0x40:
                condition = (accumulator & operand) != 0;
                break;
            default:
                return 0;
            }
            pc += condition ? insn->yes : insn->no;
            break;
        }
        case 6:
            return code == 0x16 ? accumulator : insn->value;
        case 7:
            if (code == 0x07)
                index = accumulator;
            else
                accumulator = index;
            break;
        }
    }
    return 0;
}

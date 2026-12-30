// Reads the finished target_micro executable, disassembles it from its entry
// point and checks its size and every instruction. Works on ELF64 and PE32+ files.
#include <Zydis/Zydis.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <optional>
#include <string_view>
#include <vector>

namespace {

constexpr std::size_t kMaxFileSize = 16 * 1024;

using Bytes = std::vector<std::uint8_t>;

template <typename T>
std::optional<T> read_at(const Bytes& file, std::uint64_t offset) {
    if (offset > file.size() || file.size() - offset < sizeof(T)) {
        return std::nullopt;
    }
    T value;
    std::memcpy(&value, file.data() + offset, sizeof(T));
    return value;
}

std::optional<std::uint64_t> elf_entry_offset(const Bytes& file) {
    const auto entry = read_at<std::uint64_t>(file, 24);
    const auto table = read_at<std::uint64_t>(file, 32);
    const auto count = read_at<std::uint16_t>(file, 56);
    if (!entry || !table || !count) {
        return std::nullopt;
    }
    for (std::uint64_t i = 0; i < *count; ++i) {
        const std::uint64_t header = *table + i * 56;
        const auto type = read_at<std::uint32_t>(file, header);
        const auto offset = read_at<std::uint64_t>(file, header + 8);
        const auto address = read_at<std::uint64_t>(file, header + 16);
        const auto size = read_at<std::uint64_t>(file, header + 32);
        if (type && offset && address && size && *type == 1 /* PT_LOAD */ &&
            *entry >= *address && *entry - *address < *size) {
            return *offset + (*entry - *address);
        }
    }
    return std::nullopt;
}

std::optional<std::uint64_t> pe_entry_offset(const Bytes& file) {
    const auto pe = read_at<std::uint32_t>(file, 0x3C);
    if (!pe || read_at<std::uint32_t>(file, *pe) != 0x00004550U) {
        return std::nullopt;
    }
    const std::uint64_t optional_header = std::uint64_t{*pe} + 24;
    const auto count = read_at<std::uint16_t>(file, std::uint64_t{*pe} + 6);
    const auto optional_size = read_at<std::uint16_t>(file, std::uint64_t{*pe} + 20);
    const auto entry = read_at<std::uint32_t>(file, optional_header + 16);
    if (!count || !optional_size || !entry) {
        return std::nullopt;
    }
    for (std::uint64_t i = 0; i < *count; ++i) {
        const std::uint64_t section = optional_header + *optional_size + i * 40;
        const auto address = read_at<std::uint32_t>(file, section + 12);
        const auto size = read_at<std::uint32_t>(file, section + 16);
        const auto offset = read_at<std::uint32_t>(file, section + 20);
        if (address && size && offset && *entry >= *address && *entry - *address < *size) {
            return std::uint64_t{*offset} + (*entry - *address);
        }
    }
    return std::nullopt;
}

// Branch targets are printed relative to _start, which is address 0 here.
constexpr std::array<std::string_view, 17> kLoop = {
    "mov ecx, 0x40",
    "mov r8d, 0x01",
    "xor eax, eax",
    "xor edx, edx",
    "xor r9d, r9d",
    "add rax, r8",  // loop start, offset 0x12
    "xor rdx, rax",
    "shl r8, 0x01",
    "ror rdx, 0x07",
    "push rdx",
    "xor [rsp], rcx",
    "pop r10",
    "test r10b, 0x01",
    "jnz 0x000000000000002F",
    "add r9, r10",
    "dec ecx",
    "jnz 0x0000000000000012",
};

}  // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::printf("usage: test_target_micro <path to target_micro>\n");
        return 2;
    }
    std::ifstream stream(argv[1], std::ios::binary);
    const Bytes file{std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
    std::printf("size: %zu bytes\n", file.size());
    if (file.empty() || file.size() >= kMaxFileSize) {
        std::printf("FAIL: expected 1 to %zu bytes\n", kMaxFileSize - 1);
        return 1;
    }

    const bool is_elf = read_at<std::uint32_t>(file, 0) == 0x464C457FU;
    const auto entry = is_elf ? elf_entry_offset(file) : pe_entry_offset(file);
    if (!entry || *entry >= file.size()) {
        std::printf("FAIL: no entry point found\n");
        return 1;
    }

    int failures = 0;
    std::uint64_t offset = 0;
    for (const std::string_view expected : kLoop) {
        ZydisDisassembledInstruction instruction;
        const std::uint64_t position = *entry + offset;
        if (position >= file.size() ||
            !ZYAN_SUCCESS(ZydisDisassembleIntel(ZYDIS_MACHINE_MODE_LONG_64, offset,
                                                file.data() + position, file.size() - position,
                                                &instruction))) {
            std::printf("FAIL: cannot decode _start+0x%llx\n",
                        static_cast<unsigned long long>(offset));
            return 1;
        }
        const bool matches = expected == instruction.text;
        std::printf("%s _start+0x%02llx  %s\n", matches ? "ok  " : "FAIL",
                    static_cast<unsigned long long>(offset), instruction.text);
        if (!matches) {
            std::printf("     expected: %.*s\n", static_cast<int>(expected.size()), expected.data());
            ++failures;
        }
        offset += instruction.info.length;
    }
    return failures == 0 ? 0 : 1;
}

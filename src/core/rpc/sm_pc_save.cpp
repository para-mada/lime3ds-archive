// Copyright 2026 LimoMada3DS contributors
// Licensed under GPLv2 or any later version
#include "core/rpc/sm_pc_save.h"

#ifdef _WIN32
#include <algorithm>
#include <array>
#include <filesystem>
#include <memory>
#include <windows.h>
#include <cryptopp/aes.h>
#include <cryptopp/filters.h>
#include <cryptopp/hex.h>
#include <cryptopp/integer.h>
#include <cryptopp/osrng.h>
#include <cryptopp/sha.h>
#include <fmt/format.h>
#include "common/file_util.h"
#include "common/scope_exit.h"
#include "common/string_util.h"
#include "core/rpc/sm_pc_slot.h"
#include "core/rpc/sm_party_revive.h"
#endif

namespace Core::RPC::SmPc {

namespace {
struct Witness;
}

#ifdef _WIN32
namespace {

constexpr std::size_t MainSize = 0x6be00;
constexpr std::size_t BoxOffset = 0x4e00;
constexpr std::size_t BoxSize = 0x36600;
constexpr std::size_t SlotSize = BoxSlot::extent;
constexpr std::size_t TeamReferences = 0x4cd8;
constexpr std::size_t SignatureOffset = 0x6bb00;
constexpr std::size_t SignatureSize = 0x80;
constexpr std::size_t ChecksumTable = 0x6bc00;
constexpr std::size_t BoxBlock = 14;
using Main = std::array<u8, MainSize>;
using Digest = std::array<u8, 32>;

struct Witness {
    u32 version = 1;
    u32 slot{};
    Digest pokemon{};
    Digest before{};
    Digest after{};
    std::array<u8, SlotSize> previous{};
    std::array<u8, SlotSize> replacement{};

    bool operator==(const Witness&) const = default;
};
static_assert(sizeof(Witness) == 2 * sizeof(u32) + 3 * sizeof(Digest) + 2 * SlotSize);

Digest Hash(std::span<const u8> bytes) {
    Digest result{};
    CryptoPP::SHA256{}.CalculateDigest(result.data(), bytes.data(), bytes.size());
    return result;
}

// Offsets and lengths of the blocks used by the Sun/Moon checksum table.
constexpr std::pair<std::size_t, std::size_t> Blocks[]{
    {0x00000, 0x00de0}, {0x00e00, 0x0007c}, {0x01000, 0x00014}, {0x01200, 0x000c0},
    {0x01400, 0x0061c}, {0x01c00, 0x00e00}, {0x02a00, 0x00f78}, {0x03a00, 0x00228},
    {0x03e00, 0x00104}, {0x04000, 0x00200}, {0x04200, 0x00020}, {0x04400, 0x00004},
    {0x04600, 0x00058}, {0x04800, 0x005e6}, {BoxOffset, BoxSize}, {0x3b400, 0x0572c},
    {0x40c00, 0x00008}, {0x40e00, 0x01080}, {0x42000, 0x01a08}, {0x43c00, 0x06408},
    {0x4a200, 0x06408}, {0x50800, 0x03998}, {0x54200, 0x00100}, {0x54400, 0x00100},
    {0x54600, 0x10528}, {0x64c00, 0x00204}, {0x65000, 0x00b60}, {0x65c00, 0x03f50},
    {0x69c00, 0x00358}, {0x6a000, 0x00728}, {0x6a800, 0x00200}, {0x6aa00, 0x00718},
    {0x6b200, 0x001fc}, {0x6b400, 0x00200}, {0x6b600, 0x00120}, {0x6b800, 0x001c8},
    {0x6ba00, 0x00200},
};

constexpr std::size_t ChecksumOffset(std::size_t block) {
    return ChecksumTable + 0x1a + block * 8;
}

u16 Crc(std::span<const u8> bytes) {
    u16 crc = 0xffff;
    for (u8 byte : bytes) {
        crc ^= byte;
        for (int bit = 0; bit < 8; ++bit) {
            crc = static_cast<u16>((crc >> 1) ^ ((crc & 1) ? 0xa001 : 0));
        }
    }
    return static_cast<u16>(~crc);
}

std::array<u8, 32> TableHash(const Main& main) {
    std::array<u8, 32> digest{};
    CryptoPP::SHA256{}.CalculateDigest(digest.data(), main.data() + ChecksumTable, 0x140);
    return digest;
}

// The save signature has a clear 32-byte digest followed by the encrypted MemeCrypto
// payload. This is the Sun/Moon format also used by PokeMada's SmMemeCrypto.
void Sign(Main& main) {
    static const std::string der = [] {
        std::string value;
        CryptoPP::StringSource(
            "307c300d06092a864886f70d0101010500036b003068026100"
            "b61e192091f90a8f76a6eaaa9a3ce58c863f39ae253f037816f5975854e07a9a"
            "456601e7c94c29759fe155c064eddfa111443f81ef1a428cf6cd32f9dac9d48e"
            "94cfb3f690120e8e6b9111addaf11e7c96208c37c0143ff2bf3d7e831141a973"
            "0203010001", true, new CryptoPP::HexDecoder(new CryptoPP::StringSink(value)));
        return value;
    }();
    static const CryptoPP::Integer modulus{reinterpret_cast<const u8*>(der.data()) + 0x18, 0x61};
    static const CryptoPP::Integer exponent{
        "0x00775455668fff3cba3026c2d0b26b8085895958341157aeb03b6b0495ee5780"
        "3e2186eb6cb2eb62a71df18a3c9c6579077670961b3a6102dabe5a194ab58c32"
        "50aed597fc78978a326db1d7b28dcccb2a3e014edbd397ad33b8f28cd525054251"};
    auto signature = std::span<u8>{main}.subspan<SignatureOffset, SignatureSize>();
    const auto digest = TableHash(main);
    std::copy(digest.begin(), digest.end(), signature.begin());
    std::array<u8, 20> sha1{};
    CryptoPP::SHA1{}.CalculateDigest(sha1.data(), signature.data(), signature.size() - 8);
    std::copy_n(sha1.begin(), 8, signature.end() - 8);

    CryptoPP::SHA1 key_hash;
    key_hash.Update(reinterpret_cast<const u8*>(der.data()), der.size());
    key_hash.Update(digest.data(), digest.size());
    key_hash.Final(sha1.data());
    CryptoPP::AES::Encryption aes{sha1.data(), 16};
    auto payload = signature.subspan<32>();
    std::array<u8, 16> previous{};
    for (std::size_t i = 0; i < payload.size(); i += 16) {
        for (std::size_t j = 0; j < previous.size(); ++j) {
            payload[i + j] ^= previous[j];
        }
        aes.ProcessBlock(payload.data() + i, previous.data());
        std::copy(previous.begin(), previous.end(), payload.begin() + i);
    }
    for (std::size_t i = 0; i < previous.size(); ++i) {
        previous[i] ^= payload[i];
    }
    std::array<u8, 16> subkey{};
    for (std::size_t i = 0; i < subkey.size(); ++i) {
        subkey[i] = static_cast<u8>((previous[i] << 1) |
                                    (i + 1 < previous.size() ? previous[i + 1] >> 7 : 0));
    }
    if (previous.front() & 0x80) {
        subkey.back() ^= 0x87;
    }
    for (std::size_t i = 0; i < payload.size(); ++i) {
        payload[i] ^= subkey[i % subkey.size()];
    }
    previous.fill(0);
    for (std::size_t end = payload.size(); end > 0; end -= 16) {
        auto block = payload.subspan(end - 16, 16);
        std::array<u8, 16> encrypted{};
        aes.ProcessBlock(block.data(), encrypted.data());
        for (std::size_t i = 0; i < block.size(); ++i) {
            const u8 input = block[i];
            block[i] = encrypted[i] ^ previous[i];
            previous[i] = input;
        }
    }
    payload.front() &= 0x7f;
    const CryptoPP::Integer input{payload.data(), payload.size()};
    a_exp_b_mod_c(input, exponent, modulus).Encode(payload.data(), payload.size());
}

bool VerifyMain(Main& main) {
    const auto digest = TableHash(main);
    if (!std::equal(digest.begin(), digest.end(), main.begin() + SignatureOffset)) {
        return false;
    }
    std::fill_n(main.begin() + SignatureOffset, SignatureSize, 0);
    const auto bytes = std::span<u8>{main};
    for (std::size_t i = 0; i < std::size(Blocks); ++i) {
        const auto [offset, size] = Blocks[i];
        if (PcSlotDetail::Word(bytes, ChecksumOffset(i)) != Crc(bytes.subspan(offset, size))) {
            return false;
        }
    }
    return true;
}

bool EditMain(Main& main, SaveOperation operation, std::size_t ram_slot, BoxSlot pokemon,
              BoxSlot replacement) {
    const auto identity = ReadPk7Identity(pokemon);
    if (!identity || !VerifyMain(main)) return false;
    const auto bytes = std::span<u8>{main};
    const auto boxes = bytes.subspan<BoxOffset, BoxSize>();
    std::size_t found = boxes.size();
    for (std::size_t offset = 0; offset < boxes.size(); offset += SlotSize) {
        const BoxSlot slot{boxes.data() + offset, SlotSize};
        if (!std::equal(slot.begin(), slot.begin() + 4, pokemon.begin()) ||
            ReadPk7Identity(slot) != identity) {
            continue;
        }
        if (found != boxes.size() || !std::equal(slot.begin(), slot.end(), pokemon.begin())) {
            return false;
        }
        found = offset;
    }
    const auto first = std::search(bytes.begin(), bytes.end(), pokemon.begin(), pokemon.end());
    if (operation == SaveOperation::Insert) {
        // The destination must be empty in both versions of the boxes. An unsaved
        // move may have freed it in RAM while main still holds another Pokémon.
        if (ram_slot >= boxes.size() / SlotSize || found != boxes.size() || first != bytes.end()) {
            return false;
        }
        found = ram_slot * SlotSize;
        if (!PcSlotDetail::Empty(boxes.subspan(found, SlotSize))) {
            return false;
        }
    } else {
        // An exact second copy anywhere in main is ambiguous even outside saved boxes.
        if (found == boxes.size() || first != bytes.begin() + BoxOffset + found ||
            std::search(first + SlotSize, bytes.end(), pokemon.begin(), pokemon.end()) != bytes.end()) {
            return false;
        }
        if (operation == SaveOperation::CheckInsertion) {
            return found / SlotSize == ram_slot;
        }
    }
    for (std::size_t index = 0; index < 36; ++index) {
        const u16 reference = PcSlotDetail::Word(bytes, TeamReferences + index * 2);
        if (reference == 0xffff) {
            continue;
        }
        const auto box = reference >> 8;
        const auto slot = reference & 0xff;
        if (box >= 32 || slot >= 30 || static_cast<std::size_t>(box * 30 + slot) == found / SlotSize) {
            return false;
        }
    }
    if (operation != SaveOperation::CheckRemoval) {
        std::copy(replacement.begin(), replacement.end(), boxes.begin() + found);
        const auto checksum = Crc(boxes);
        main[ChecksumOffset(BoxBlock)] = static_cast<u8>(checksum);
        main[ChecksumOffset(BoxBlock) + 1] = static_cast<u8>(checksum >> 8);
        Sign(main);
    }
    return true;
}

using Handle = std::unique_ptr<void, decltype(&CloseHandle)>;

std::wstring HostPath(const std::string& name) {
    std::error_code error;
    auto absolute = std::filesystem::absolute(Common::UTF8ToUTF16W(name), error);
    if (error) {
        return {};
    }
    const auto path = absolute.lexically_normal().make_preferred().native();
    if (path.starts_with(L"\\\\?\\")) {
        return path;
    }
    if (path.starts_with(L"\\\\")) {
        return L"\\\\?\\UNC\\" + path.substr(2);
    }
    return L"\\\\?\\" + path;
}

Handle OpenMain(const std::wstring& name) {
    // An open guest writer prevents this operation. Sharing deletion lets our atomic
    // replacement proceed while the original file remains protected from in-place writes.
    const HANDLE handle = CreateFileW(name.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                                      nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    return Handle{handle == INVALID_HANDLE_VALUE ? nullptr : handle, CloseHandle};
}

bool ReadMain(HANDLE handle, Main& main, BY_HANDLE_FILE_INFORMATION& info) {
    DWORD read = 0;
    return handle && GetFileInformationByHandle(handle, &info) &&
           !(info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) &&
           info.nFileSizeHigh == 0 && info.nFileSizeLow == main.size() &&
           ReadFile(handle, main.data(), static_cast<DWORD>(main.size()), &read, nullptr) &&
           read == main.size();
}

bool SameFile(const BY_HANDLE_FILE_INFORMATION& a, const BY_HANDLE_FILE_INFORMATION& b) {
    return a.dwVolumeSerialNumber == b.dwVolumeSerialNumber &&
           a.nFileIndexHigh == b.nFileIndexHigh && a.nFileIndexLow == b.nFileIndexLow;
}

std::wstring ReceiptPath(const std::string& directory, TransferId id, std::string_view operation) {
    if (directory.empty() || std::ranges::all_of(id, [](u8 byte) { return byte == 0; })) {
        return {};
    }
    const auto archive = HostPath(directory + "main");
    const auto& user_directory = FileUtil::GetUserPath(FileUtil::UserPath::UserDir);
    if (archive.empty() || user_directory.empty()) return {};
    const auto archive_hash = Hash({reinterpret_cast<const u8*>(archive.data()),
                                    archive.size() * sizeof(wchar_t)});
    std::string key;
    for (u8 byte : std::span{archive_hash}.first<16>()) {
        key += fmt::format("{:02x}", byte);
    }
    for (u8 byte : id) {
        key += fmt::format("{:02x}", byte);
    }
    // Keep the receipt outside the emulated SD card, bound to the active archive path.
    return HostPath(fmt::format("{}/.pokemada-{}-{}.receipt", user_directory, key, operation));
}

std::wstring WitnessPath(const std::string& directory, TransferId id, SaveOperation operation) {
    return ReceiptPath(directory, id, operation == SaveOperation::Remove ? "remove" : "insert");
}

struct RevivalReceipt {
    SpecimenIdentity specimen{};
    Digest original{};
    Digest edited{};
    bool operator==(const RevivalReceipt&) const = default;
};

template <typename Record>
bool ReadRecord(const std::wstring& path, Record& record) {
    const auto file = OpenMain(path);
    BY_HANDLE_FILE_INFORMATION info{};
    DWORD count{};
    return file && GetFileInformationByHandle(file.get(), &info) &&
           !(info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) &&
           info.nFileSizeHigh == 0 && info.nFileSizeLow == sizeof(record) &&
           ReadFile(file.get(), &record, sizeof(record), &count, nullptr) &&
           count == sizeof(record);
}

bool ReadWitness(const std::wstring& path, Witness& record) {
    return ReadRecord(path, record) && record.version == 1 && record.slot < BoxSize / SlotSize;
}

template <typename Record>
bool WriteNewRecord(const std::wstring& path, const Record& record) {
    const HANDLE raw = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
    if (raw == INVALID_HANDLE_VALUE) return false;
    DWORD count{};
    const bool written = WriteFile(raw, &record, sizeof(record), &count, nullptr) &&
                         count == sizeof(record) && FlushFileBuffers(raw);
    CloseHandle(raw);
    if (!written) {
        DeleteFileW(path.c_str());
    }
    return written;
}

bool SaveWitness(const std::wstring& path, const Witness& record) {
    Witness existing{};
    return WriteNewRecord(path, record) || (ReadWitness(path, existing) && existing == record);
}

bool SaveRevivalReceipt(const std::wstring& path, const RevivalReceipt& receipt) {
    RevivalReceipt existing{};
    return WriteNewRecord(path, receipt) || (ReadRecord(path, existing) && existing == receipt);
}

// Main keeps a contiguous 260-byte EK7 per party slot. Current and max HP
// reside in the independently encrypted tail, outside the stored PK7 checksum.
enum class PartyEdit { Ineligible, AlreadyAlive, Updated };
PartyEdit EditPartyHp(Main& main, const SpecimenIdentity& specimen) {
    constexpr std::size_t PartyBlock = 4;
    constexpr std::size_t PartyRecordSize = 0x104;
    constexpr std::size_t CurrentHp = 0xf0;
    constexpr auto PartyOffset = Blocks[PartyBlock].first;
    if (!VerifyMain(main)) return PartyEdit::Ineligible;
    auto data = std::span<u8>{main};
    std::size_t found{};
    for (std::size_t offset = PartyOffset; offset < PartyOffset + PartyRecordSize * 6;
         offset += PartyRecordSize) {
        const BoxSlot stored{data.data() + offset, BoxSlot::extent};
        if (ReadPk7Identity(stored) == specimen) {
            if (found) return PartyEdit::Ineligible;
            found = offset;
        }
    }
    if (!found) return PartyEdit::Ineligible;
    const BoxSlot stored{data.data() + found, BoxSlot::extent};
    const auto key = SmPartyStatCipher(stored, CurrentHp - BoxSlot::extent);
    const auto max_hp = PcSlotDetail::Word(data, found + CurrentHp + 2) ^
                        SmPartyStatCipher(stored, CurrentHp + 2 - BoxSlot::extent);
    const auto hp = PcSlotDetail::Word(data, found + CurrentHp) ^ key;
    if (max_hp == 0 || max_hp > 714 || hp > max_hp) return PartyEdit::Ineligible;
    if (hp != 0) return PartyEdit::AlreadyAlive;
    data[found + CurrentHp] ^= 1;
    const auto [offset, size] = Blocks[PartyBlock];
    const auto checksum = Crc(data.subspan(offset, size));
    data[ChecksumOffset(PartyBlock)] = static_cast<u8>(checksum);
    data[ChecksumOffset(PartyBlock) + 1] = static_cast<u8>(checksum >> 8);
    Sign(main);
    return PartyEdit::Updated;
}

} // namespace
#endif

static SaveResult WriteBoxChange(const std::string& directory, SaveOperation operation, std::size_t slot,
                                 BoxSlot pokemon, BoxSlot current, BoxSlot replacement,
                                 std::chrono::steady_clock::time_point deadline,
                                 const std::function<bool(BoxSlot)>& write_and_verify_ram,
                                 const Witness* witness) {
#ifdef _WIN32
    if (directory.empty()) {
        return SaveResult::SaveUnavailable;
    }
    const auto name = HostPath(directory + "main");
    auto original_handle = OpenMain(name);
    auto original = std::make_unique<Main>();
    BY_HANDLE_FILE_INFORMATION original_info{};
    if (!ReadMain(original_handle.get(), *original, original_info) ||
        (original_info.dwFileAttributes & FILE_ATTRIBUTE_READONLY)) {
        return SaveResult::SaveUnavailable;
    }
    auto updated = std::make_unique<Main>(*original);
    std::wstring temporary;
    try {
        if (!EditMain(*updated, operation, slot, pokemon, replacement)) {
            return SaveResult::SaveUnavailable;
        }
        if (witness && (Hash(*original) != witness->before || Hash(*updated) != witness->after)) {
            return SaveResult::Uncertain;
        }
        if (operation == SaveOperation::CheckRemoval || operation == SaveOperation::CheckInsertion) {
            return SaveResult::Ok;
        }
        CryptoPP::AutoSeededRandomPool rng;
        temporary = HostPath(fmt::format("{}main.pokemada-{:016x}{:016x}.tmp", directory,
            (u64{rng.GenerateWord32()} << 32) | rng.GenerateWord32(),
            (u64{rng.GenerateWord32()} << 32) | rng.GenerateWord32()));
    } catch (const CryptoPP::Exception&) {
        return SaveResult::SaveUnavailable;
    }

    const HANDLE raw = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
    if (raw == INVALID_HANDLE_VALUE) {
        return SaveResult::SaveUnavailable;
    }
    SCOPE_EXIT({ DeleteFileW(temporary.c_str()); });
    {
        const Handle staging{raw, CloseHandle};
        DWORD written = 0;
        if (!WriteFile(staging.get(), updated->data(), static_cast<DWORD>(updated->size()), &written,
                       nullptr) || written != updated->size() || !FlushFileBuffers(staging.get())) {
            return SaveResult::SaveUnavailable;
        }
    }

    auto active = OpenMain(name);
    auto actual = std::make_unique<Main>();
    BY_HANDLE_FILE_INFORMATION active_info{};
    if (!active || !GetFileInformationByHandle(active.get(), &active_info) ||
        !SameFile(original_info, active_info)) {
        return SaveResult::SaveUnavailable;
    }
    if (std::chrono::steady_clock::now() >= deadline) {
        return SaveResult::Busy;
    }
    if (!write_and_verify_ram(replacement)) {
        write_and_verify_ram(current);
        return SaveResult::Uncertain;
    }
    active.reset();
    original_handle.reset();
    const bool replaced = MoveFileExW(temporary.c_str(), name.c_str(),
                                      MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    BY_HANDLE_FILE_INFORMATION actual_info{};
    const auto saved = OpenMain(name);
    if (!ReadMain(saved.get(), *actual, actual_info)) {
        return SaveResult::Uncertain;
    }
    if (replaced && *actual == *updated) {
        return SaveResult::Ok;
    }
    if (SameFile(original_info, actual_info) && *actual == *original && write_and_verify_ram(current)) {
        return SaveResult::SaveUnavailable;
    }
    return SaveResult::Uncertain;
#else
    // The guarded host-file replacement currently uses Windows file sharing semantics.
    return SaveResult::SaveUnavailable;
#endif
}

SaveResult PersistBoxChange(const std::string& directory, SaveOperation operation, std::size_t slot,
                           BoxSlot pokemon, BoxSlot current, BoxSlot replacement,
                           std::chrono::steady_clock::time_point deadline,
                           const std::function<bool(BoxSlot)>& write_and_verify_ram) {
    return WriteBoxChange(directory, operation, slot, pokemon, current, replacement, deadline,
                          write_and_verify_ram, nullptr);
}

SaveResult ReserveTransfer(const std::string& directory, SaveOperation operation, TransferId id,
                           std::size_t slot, BoxSlot pokemon, BoxSlot current, BoxSlot replacement) {
#ifdef _WIN32
    const auto path = WitnessPath(directory, id, operation);
    if (path.empty()) return SaveResult::SaveUnavailable;
    auto main = std::make_unique<Main>();
    BY_HANDLE_FILE_INFORMATION info{};
    const auto file = OpenMain(HostPath(directory + "main"));
    if (!ReadMain(file.get(), *main, info) || (info.dwFileAttributes & FILE_ATTRIBUTE_READONLY)) {
        return SaveResult::SaveUnavailable;
    }
    try {
        Witness witness{};
        witness.before = Hash(*main);
        witness.pokemon = Hash(pokemon);
        witness.slot = static_cast<u32>(slot);
        std::ranges::copy(current, witness.previous.begin());
        std::ranges::copy(replacement, witness.replacement.begin());
        if (!EditMain(*main, operation, slot, pokemon, replacement)) return SaveResult::SaveUnavailable;
        witness.after = Hash(*main);
        return SaveWitness(path, witness) ? SaveResult::Ok : SaveResult::Uncertain;
    } catch (const CryptoPP::Exception&) {
        return SaveResult::SaveUnavailable;
    }
#else
    return SaveResult::SaveUnavailable;
#endif
}

TransferReply ResumeTransfer(const std::string& directory, SaveOperation operation, TransferId id,
                             BoxSlot pokemon, std::span<const u8> live_boxes,
                             std::chrono::steady_clock::time_point deadline,
                             const std::function<bool(std::size_t)>& safe_slot,
                             const std::function<bool(std::size_t, BoxSlot)>& write_and_verify_ram) {
#ifdef _WIN32
    Witness witness{};
    if (live_boxes.size() != BoxSize || !ReadWitness(WitnessPath(directory, id, operation), witness) ||
        witness.pokemon != Hash(pokemon)) {
        return {SaveResult::NoWitness};
    }
    auto main = std::make_unique<Main>();
    BY_HANDLE_FILE_INFORMATION info{};
    {
        const auto file = OpenMain(HostPath(directory + "main"));
        if (!ReadMain(file.get(), *main, info)) return {SaveResult::Uncertain};
    }
    const auto digest = Hash(*main);
    const auto live = live_boxes.subspan(witness.slot * SlotSize, SlotSize);
    if (digest == witness.after && std::ranges::equal(live, witness.replacement)) {
        return {SaveResult::Ok, witness.slot};
    }
    if (digest != witness.before || !std::ranges::equal(live, witness.previous) || !safe_slot(witness.slot)) {
        return {SaveResult::Uncertain};
    }
    return {WriteBoxChange(directory, operation, witness.slot, pokemon, witness.previous,
                           witness.replacement, deadline,
                           [&](BoxSlot bytes) { return write_and_verify_ram(witness.slot, bytes); }, &witness),
            witness.slot};
#else
    return {SaveResult::SaveUnavailable};
#endif
}

ReviveResult PersistPartyRevival(const std::string& directory, TransferId id,
                                const SpecimenIdentity& specimen, bool field_ready,
                                std::chrono::steady_clock::time_point deadline,
                                const std::function<ReviveResult(bool)>& write_or_restore_ram) {
#ifdef _WIN32
    const auto intent = ReceiptPath(directory, id, "revive-pending-v1");
    const auto complete = ReceiptPath(directory, id, "revive-v1");
    if (intent.empty() || complete.empty()) return ReviveResult::Busy;
    RevivalReceipt record{};
    if (GetFileAttributesW(complete.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return ReadRecord(complete, record) && record.specimen == specimen
                   ? ReviveResult::Ok : ReviveResult::Uncertain;
    }
    if (!field_ready) return ReviveResult::WaitForField;

    const auto path = HostPath(directory + "main");
    auto file = OpenMain(path);
    auto original = std::make_unique<Main>();
    BY_HANDLE_FILE_INFORMATION original_info{};
    if (!ReadMain(file.get(), *original, original_info)) return ReviveResult::Busy;

    try {
        if (GetFileAttributesW(intent.c_str()) != INVALID_FILE_ATTRIBUTES) {
            // The disk commit can prove an interrupted operation only if it produced
            // a distinct, exact save image. A RAM-only partial write stays pending.
            if (ReadRecord(intent, record) && record.specimen == specimen &&
                record.edited != record.original && Hash(*original) == record.edited &&
                SaveRevivalReceipt(complete, record))
                return ReviveResult::Ok;
            return ReviveResult::Uncertain;
        }

        if (original_info.dwFileAttributes & FILE_ATTRIBUTE_READONLY) return ReviveResult::Busy;
        auto edited = std::make_unique<Main>(*original);
        const auto edit = EditPartyHp(*edited, specimen);
        if (edit == PartyEdit::Ineligible) return ReviveResult::Ineligible;
        const bool update_disk = edit == PartyEdit::Updated;
        record = {specimen, Hash(*original), update_disk ? Hash(*edited) : Hash(*original)};

        // A complete staged image precedes the intent and RAM write. Neither the
        // guest nor a concurrent retry can observe a partially written main.
        std::wstring tmp;
        if (update_disk) {
            CryptoPP::AutoSeededRandomPool rng;
            tmp = HostPath(fmt::format("{}main.pokemada-revive-{:08x}{:08x}.tmp", directory,
                                       rng.GenerateWord32(), rng.GenerateWord32()));
            if (!WriteNewRecord(tmp, *edited)) return ReviveResult::Busy;
        }
        SCOPE_EXIT({ if (update_disk) DeleteFileW(tmp.c_str()); });
        auto active = OpenMain(path);
        BY_HANDLE_FILE_INFORMATION active_info{};
        if (!active || !GetFileInformationByHandle(active.get(), &active_info) ||
            !SameFile(original_info, active_info) ||
            std::chrono::steady_clock::now() >= deadline)
            return ReviveResult::Busy;
        if (!WriteNewRecord(intent, record)) return ReviveResult::Uncertain;
        const auto applied = write_or_restore_ram(false);
        if (applied != ReviveResult::Ok) {
            if (applied == ReviveResult::Uncertain || !DeleteFileW(intent.c_str()))
                return ReviveResult::Uncertain;
            return applied;
        }
        if (update_disk) {
            active.reset();
            file.reset();
            const bool replaced = MoveFileExW(tmp.c_str(), path.c_str(),
                                              MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
            auto actual = std::make_unique<Main>();
            BY_HANDLE_FILE_INFORMATION actual_info{};
            const auto saved = OpenMain(path);
            if (!ReadMain(saved.get(), *actual, actual_info)) return ReviveResult::Uncertain;
            if (!replaced && SameFile(original_info, actual_info) && *original == *actual &&
                write_or_restore_ram(true) == ReviveResult::Ok && DeleteFileW(intent.c_str()))
                return ReviveResult::Busy;
            if (*edited != *actual) return ReviveResult::Uncertain;
        }
        return SaveRevivalReceipt(complete, record) ? ReviveResult::Ok : ReviveResult::Uncertain;
    } catch (const CryptoPP::Exception&) {
        return ReviveResult::Uncertain;
    }
#else
    return ReviveResult::Busy;
#endif
}

} // namespace Core::RPC::SmPc

// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

// Builds a synthetic encrypted NCCH and loads it through NCCHContainer, so the whole encrypted
// path is exercised without needing a dumped game: key derivation, the per section CTR values, the
// ExeFS/RomFS decryption, and the fallback for images whose extended header claims that .code is
// compressed while it is stored decompressed (which is what several decrypted or re-packed dumps
// look like).

#include <algorithm>
#include <array>
#include <compare>
#include <filesystem>
#include <span>
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include <cryptopp/aes.h>
#include <cryptopp/modes.h>
#include "common/alignment.h"
#include "common/file_util.h"
#include "core/file_sys/ncch_container.h"
#include "core/file_sys/romfs_reader.h"
#include "core/hw/aes/key.h"
#include "core/loader/loader.h"

namespace {

constexpr std::size_t kBlockSize = 0x200;
constexpr std::size_t kExHeaderSize = 0x400;
constexpr std::size_t kExeFsHeaderSize = 0x200;
constexpr std::size_t kRomFsHeaderSize = 0x1000;

// AES-CTR like the console does it: the counter is the 128 bit big endian stream position and the
// section's IV is the initial value of that stream.
void EncryptWithCtr(const HW::AES::AESKey& key, const HW::AES::AESIV& iv, std::size_t stream_offset,
                    u8* data, std::size_t length) {
    if (length == 0) {
        return;
    }
    CryptoPP::CTR_Mode<CryptoPP::AES>::Encryption cipher(key.data(), key.size(), iv.data());
    if (stream_offset != 0) {
        cipher.Seek(stream_offset);
    }
    cipher.ProcessData(data, data, length);
}

struct Keys {
    HW::AES::AESKey primary{};
    HW::AES::AESKey secondary{};
};

// Derives the keys the same way the console (and NCCHContainer) does it, from the key that is
// stored in the NCCH signature area.
Keys DeriveKeys(const HW::AES::AESKey& key_y) {
    HW::AES::InitKeys();
    Keys keys{};
    HW::AES::SetKeyY(HW::AES::KeySlotID::NCCHSecure1, key_y);
    REQUIRE(HW::AES::IsNormalKeyAvailable(HW::AES::KeySlotID::NCCHSecure1));
    keys.primary = HW::AES::GetNormalKey(HW::AES::KeySlotID::NCCHSecure1);
    // secondary_key_slot 1 is Secure2
    HW::AES::SetKeyY(HW::AES::KeySlotID::NCCHSecure2, key_y);
    REQUIRE(HW::AES::IsNormalKeyAvailable(HW::AES::KeySlotID::NCCHSecure2));
    keys.secondary = HW::AES::GetNormalKey(HW::AES::KeySlotID::NCCHSecure2);
    return keys;
}

HW::AES::AESIV MakeCtr(const std::array<u8, 8>& partition_id, u8 tag) {
    HW::AES::AESIV ctr{};
    std::reverse_copy(partition_id.begin(), partition_id.end(), ctr.begin());
    ctr[8] = tag;
    return ctr;
}

class SyntheticNcch {
public:
    SyntheticNcch() {
        for (std::size_t i = 0; i < key_y.size(); i++) {
            key_y[i] = static_cast<u8>(0x10 + i);
        }
        keys = DeriveKeys(key_y);

        partition_id = {0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48};
        exheader_ctr = MakeCtr(partition_id, 1);
        exefs_ctr = MakeCtr(partition_id, 2);
        romfs_ctr = MakeCtr(partition_id, 3);

        code.resize(0x4000);
        for (std::size_t i = 0; i < code.size(); i++) {
            code[i] = static_cast<u8>((i * 7) >> 3);
        }
        // An ARM branch at the entry point, so the data looks like the plain code it is.
        code[0] = 0x07;
        code[1] = 0x00;
        code[2] = 0x00;
        code[3] = 0xeb;

        romfs.resize(0x3000 + kRomFsHeaderSize);
        for (std::size_t i = 0; i < romfs.size(); i++) {
            romfs[i] = static_cast<u8>(i * 13 + (i >> 8));
        }

        Build();
    }

    ~SyntheticNcch() {
        FileUtil::Delete(path);
    }

    const std::string& Path() const {
        return path;
    }

    const std::vector<u8>& Code() const {
        return code;
    }

    const std::vector<u8>& RomFs() const {
        return romfs;
    }

private:
    void Build() {
        const std::size_t exefs_offset = 4 * kBlockSize;
        const std::size_t exefs_size = Common::AlignUp(kExeFsHeaderSize + code.size(), kBlockSize);
        const std::size_t romfs_offset = exefs_offset + exefs_size;
        const std::size_t romfs_size = Common::AlignUp(romfs.size(), kBlockSize);
        const std::size_t file_size = romfs_offset + romfs_size;

        std::vector<u8> file(file_size, 0);

        FileSys::NCCH_Header header{};
        std::memcpy(header.signature, key_y.data(), key_y.size());
        header.magic = FileUtil::MakeMagic('N', 'C', 'C', 'H');
        header.content_size = 0x1234; // not the file size: this image is not a "proto" one
        std::memcpy(header.partition_id, partition_id.data(), partition_id.size());
        header.version = 2;
        header.program_id = 0x0004000000126300ULL;
        header.extended_header_size = kExHeaderSize;
        header.secondary_key_slot = 1; // Secure2
        header.content_unit_size = 0;
        header.fixed_key.Assign(0);
        header.no_romfs.Assign(0);
        header.no_crypto.Assign(0);
        header.seed_crypto.Assign(0);
        header.is_executable.Assign(1);
        header.exefs_offset = static_cast<u32>(exefs_offset / kBlockSize);
        header.exefs_size = static_cast<u32>(exefs_size / kBlockSize);
        header.romfs_offset = static_cast<u32>(romfs_offset / kBlockSize);
        header.romfs_size = static_cast<u32>(romfs_size / kBlockSize);
        std::memcpy(file.data(), &header, sizeof(header));

        // Extended header: codeset info with the "code is compressed" bit set, then a jump id that
        // does not match the program id, so the exheader is really treated as encrypted.
        FileSys::ExHeader_Header exheader{};
        std::memcpy(exheader.codeset_info.name, "TESTGAME", 8);
        exheader.codeset_info.flags.flag = 1; // claims .code is LZSS compressed
        exheader.codeset_info.text.address = 0x00100000;
        exheader.codeset_info.text.num_max_pages = 0x10;
        exheader.codeset_info.text.code_size = static_cast<u32>(code.size());
        exheader.codeset_info.stack_size = 0x40000;
        exheader.codeset_info.bss_size = 0;
        exheader.system_info.jump_id = 0x0004000000000001ULL;
        {
            auto* const at = file.data() + sizeof(FileSys::NCCH_Header);
            std::memcpy(at, &exheader, sizeof(exheader));
            EncryptWithCtr(keys.primary, exheader_ctr, 0, at, kExHeaderSize);
        }

        // ExeFS: one .code section, stored decompressed, encrypted with the secondary key.
        {
            FileSys::ExeFs_Header exefs_header{};
            std::memcpy(exefs_header.section[0].name, ".code", 6);
            exefs_header.section[0].offset = 0;
            exefs_header.section[0].size = static_cast<u32>(code.size());

            auto* const at = file.data() + exefs_offset;
            std::memcpy(at, &exefs_header, sizeof(exefs_header));
            std::memcpy(at + kExeFsHeaderSize, code.data(), code.size());
            EncryptWithCtr(keys.primary, exefs_ctr, 0, at, kExeFsHeaderSize);
            EncryptWithCtr(keys.secondary, exefs_ctr, kExeFsHeaderSize, at + kExeFsHeaderSize,
                           code.size());
        }

        // RomFS: the first 0x1000 bytes stay plain (the IVFC header), the data is encrypted.
        {
            auto* const at = file.data() + romfs_offset;
            std::memcpy(at, romfs.data(), romfs.size());
            EncryptWithCtr(keys.secondary, romfs_ctr, kRomFsHeaderSize, at + kRomFsHeaderSize,
                           romfs.size() - kRomFsHeaderSize);
        }

        const auto dir = std::filesystem::temp_directory_path() / "azahar-ncch-test";
        std::filesystem::create_directories(dir);
        path = (dir / "synthetic-encrypted.ncch").string();
        FileUtil::IOFile out{path, "wb"};
        REQUIRE(out.IsOpen());
        REQUIRE(out.WriteBytes(file.data(), file.size()) == file.size());
    }

    HW::AES::AESKey key_y{};
    Keys keys{};
    std::array<u8, 8> partition_id{};
    HW::AES::AESIV exheader_ctr{};
    HW::AES::AESIV exefs_ctr{};
    HW::AES::AESIV romfs_ctr{};
    std::vector<u8> code;
    std::vector<u8> romfs;
    std::string path;
};

} // namespace

TEST_CASE("NCCHContainer - encrypted image", "[core][file_sys]") {
    const SyntheticNcch fixture;

    FileSys::NCCHContainer container(fixture.Path());
    REQUIRE(container.Load() == Loader::ResultStatus::Success);

    // The ExeFS header and .code are decrypted, and the "compressed" flag that lies about the
    // section is tolerated: the code comes back exactly as it was written.
    std::vector<u8> code;
    REQUIRE(container.LoadSectionExeFS(".code", code) == Loader::ResultStatus::Success);
    REQUIRE(code == fixture.Code());

    // The RomFS reader decrypts the data that follows the IVFC header.
    std::shared_ptr<FileSys::RomFSReader> romfs;
    REQUIRE(container.ReadRomFS(romfs, false) == Loader::ResultStatus::Success);
    std::vector<u8> out(0x100, 0);
    const std::size_t read = romfs->ReadFile(0, out.size(), out.data());
    REQUIRE(read == out.size());
    const auto& plain = fixture.RomFs();
    REQUIRE(std::equal(out.begin(), out.end(), plain.begin()));
}

#pragma once

#include <archive.h>
#include <archive_entry.h>
#include <QFile>
#include <array>
#include <bit>
#include <cstdint>
#include <memory>
#include <span>
#include <stdexcept>

namespace dynamicFixture {
inline QByteArray npy(const QByteArray& shape, std::span<const float> values) {
    QByteArray header = "{'descr': '<f4', 'fortran_order': False, 'shape': " + shape + ", }";
    constexpr auto prefixBytes = 10;
    constexpr auto alignment = 64;
    const auto pad = alignment - (prefixBytes + header.size() + 1) % alignment;
    header += QByteArray(pad, ' ') + '\n';
    QByteArray result("\x93NUMPY\x01\0", 8);
    result += char(header.size() & 255);
    result += char(header.size() >> 8);
    result += header;
    for (const auto number : values) {
        const auto bits = std::bit_cast<std::uint32_t>(number);
        for (unsigned int shift = 0; shift < 32; shift += 8) {
            result += char((bits >> shift) & 255);
        }
    }
    return result;
}

inline void add(archive* writer, const char* name, const QByteArray& payload) {
    const std::unique_ptr<archive_entry, decltype(&archive_entry_free)> entry(archive_entry_new(),
                                                                              archive_entry_free);
    archive_entry_set_pathname(entry.get(), name);
    archive_entry_set_size(entry.get(), payload.size());
    archive_entry_set_filetype(entry.get(), AE_IFREG);
    archive_entry_set_perm(entry.get(), 0644);
    if (archive_write_header(writer, entry.get()) != ARCHIVE_OK ||
        archive_write_data(writer, payload.data(), payload.size()) != payload.size()) {
        throw std::runtime_error("Cannot write test NPZ member");
    }
}

inline void write(const QString& path, bool compressed, bool invalid) {
    const std::unique_ptr<archive, decltype(&archive_write_free)> writer(archive_write_new(),
                                                                         archive_write_free);
    QByteArray storage(65536, '\0');
    std::size_t bytes = 0;
    if (archive_write_set_format_zip(writer.get()) != ARCHIVE_OK ||
        (compressed ? archive_write_zip_set_compression_deflate(writer.get())
                    : archive_write_zip_set_compression_store(writer.get())) != ARCHIVE_OK ||
        archive_write_open_memory(writer.get(), storage.data(), storage.size(), &bytes) != ARCHIVE_OK) {
        throw std::runtime_error("Cannot open test NPZ");
    }
    const std::array positions{
        -1.f, 0.f, 0.f, 1.f, 0.f, 0.f, -2.f, 0.f, 0.f, 2.f, 0.f, -1.f, -3.f, 0.f, 0.f, 3.f, 0.f, -2.f};
    const std::array colors{
        1.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 1.f, 0.f, 1.f, 0.f, -.25f, .5f, .75f, 1.f, 0.f, 0.f};
    const std::array rotations{2.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f,
                               2.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f};
    add(writer.get(), "means3D.npy", npy("(3, 2, 3)", positions));
    add(writer.get(), "rgb_colors.npy", npy(invalid ? "(2, 3, 3)" : "(3, 2, 3)", colors));
    add(writer.get(), "unnorm_rotations.npy", npy("(3, 2, 4)", rotations));
    add(writer.get(), "log_scales.npy", npy("(2, 3)", std::array{-1.f, -2.f, -3.f, -2.f, -3.f, -1.f}));
    add(writer.get(), "logit_opacities.npy", npy("(2, 1)", std::array{1.f, 2.f}));
    QFile file(path);
    if (archive_write_close(writer.get()) != ARCHIVE_OK || !file.open(QIODevice::WriteOnly) ||
        file.write(storage.data(), qsizetype(bytes)) != qsizetype(bytes)) {
        throw std::runtime_error("Cannot write test NPZ");
    }
}
}

#include "nexus/wal.hpp"

#include "nexus/checksum.hpp"
#include "nexus/endian.hpp"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <utility>

#if defined(_WIN32)
#include <io.h>
#else
#include <unistd.h>
#endif

namespace nexus {

namespace {

constexpr std::size_t kWalHdrVersion = 8;
constexpr std::size_t kWalHdrLen = 10;
constexpr std::size_t kWalHdrFlags = 12;
constexpr std::size_t kWalHdrCheckpointLsn = 16;
constexpr std::size_t kWalHdrChecksum = 24;

constexpr std::size_t kRecType = 4;
constexpr std::size_t kRecFlags = 6;
constexpr std::size_t kRecLsn = 8;
constexpr std::size_t kRecPrevLsn = 16;
constexpr std::size_t kRecTxnId = 24;
constexpr std::size_t kRecPayloadLen = 32;

constexpr std::size_t kPageWriteHeaderSize = 24;

std::FILE* open_wal_binary(const std::filesystem::path& path, const char* mode) noexcept {
#if defined(_WIN32)
    const wchar_t* wmode = L"rb+";
    if (mode[0] == 'w') {
        wmode = L"wb+";
    } else if (mode[0] == 'a') {
        wmode = L"ab+";
    }
    std::FILE* fp = nullptr;
    if (_wfopen_s(&fp, path.c_str(), wmode) != 0) {
        return nullptr;
    }
    return fp;
#else
    return std::fopen(path.c_str(), mode);
#endif
}

bool sync_wal_file(std::FILE* file) noexcept {
    if (std::fflush(file) != 0) {
        return false;
    }
#if defined(_WIN32)
    const int fd = _fileno(file);
    return fd >= 0 && _commit(fd) == 0;
#else
    const int fd = fileno(file);
    return fd >= 0 && fsync(fd) == 0;
#endif
}

bool is_valid_wal_record_type(std::uint16_t raw) noexcept {
    return raw >= static_cast<std::uint16_t>(WalRecordType::Begin) &&
           raw <= static_cast<std::uint16_t>(WalRecordType::Checkpoint);
}

}  // namespace

std::array<std::uint8_t, kWalHeaderSize> WalHeader::encode() const noexcept {
    std::array<std::uint8_t, kWalHeaderSize> out{};
    std::copy(kWalMagic.begin(), kWalMagic.end(), out.begin());
    endian::write_u16_le(out, kWalHdrVersion, format_version);
    endian::write_u16_le(out, kWalHdrLen, header_length);
    endian::write_u32_le(out, kWalHdrFlags, flags);
    endian::write_u64_le(out, kWalHdrCheckpointLsn, checkpoint_lsn);
    endian::write_u32_le(out, kWalHdrChecksum, 0U);
    const std::uint32_t crc = crc32_with_zeroed_range(out, kWalHdrChecksum, 4);
    endian::write_u32_le(out, kWalHdrChecksum, crc);
    return out;
}

Result<WalHeader> WalHeader::decode(std::span<const std::uint8_t> src) {
    if (src.size() < kWalHeaderSize) {
        return make_error(ErrorCode::CorruptWal, "WAL header smaller than 32 bytes");
    }
    const auto hdr_span = src.first(kWalHeaderSize);
    if (!std::equal(kWalMagic.begin(), kWalMagic.end(), hdr_span.begin())) {
        return make_error(ErrorCode::InvalidMagic, "Invalid WAL file magic bytes");
    }
    const std::uint16_t version = endian::read_u16_le(hdr_span, kWalHdrVersion);
    if (version != kWalFormatVersion) {
        return make_error(ErrorCode::UnsupportedFormatVersion, "Unsupported WAL format version",
                          std::to_string(version));
    }
    const std::uint16_t hdr_len = endian::read_u16_le(hdr_span, kWalHdrLen);
    if (hdr_len != kWalHeaderSize) {
        return make_error(ErrorCode::CorruptWal, "Unexpected WAL header length");
    }
    const std::uint32_t stored_crc = endian::read_u32_le(hdr_span, kWalHdrChecksum);
    if (stored_crc != crc32_with_zeroed_range(hdr_span, kWalHdrChecksum, 4)) {
        return make_error(ErrorCode::ChecksumMismatch, "WAL header checksum mismatch");
    }

    WalHeader out;
    out.format_version = version;
    out.header_length = hdr_len;
    out.flags = endian::read_u32_le(hdr_span, kWalHdrFlags);
    out.checkpoint_lsn = endian::read_u64_le(hdr_span, kWalHdrCheckpointLsn);
    out.header_checksum = stored_crc;
    return out;
}

std::vector<std::uint8_t> WalRecord::encode() const {
    std::uint32_t payload_len = 0;
    if (type == WalRecordType::PageWrite) {
        payload_len = static_cast<std::uint32_t>(kPageWriteHeaderSize + before_image.size() +
                                                 after_image.size());
    } else if (type == WalRecordType::Checkpoint) {
        payload_len = 8U;
    }

    std::vector<std::uint8_t> buf(kWalRecordHeaderSize + payload_len + kWalRecordCrcSize, 0);
    std::copy(kWalRecordMagic.begin(), kWalRecordMagic.end(), buf.begin());
    endian::write_u16_le(buf, kRecType, static_cast<std::uint16_t>(type));
    endian::write_u16_le(buf, kRecFlags, 0U);
    endian::write_u64_le(buf, kRecLsn, lsn);
    endian::write_u64_le(buf, kRecPrevLsn, prev_lsn);
    endian::write_u64_le(buf, kRecTxnId, txn_id);
    endian::write_u32_le(buf, kRecPayloadLen, payload_len);

    if (type == WalRecordType::PageWrite) {
        const std::size_t p = kWalRecordHeaderSize;
        endian::write_u64_le(buf, p, collection_id);
        endian::write_u64_le(buf, p + 8U, page_id);
        endian::write_u32_le(buf, p + 16U, static_cast<std::uint32_t>(before_image.size()));
        endian::write_u32_le(buf, p + 20U, static_cast<std::uint32_t>(after_image.size()));
        std::copy(before_image.begin(), before_image.end(),
                  buf.begin() + static_cast<std::ptrdiff_t>(p + kPageWriteHeaderSize));
        std::copy(after_image.begin(), after_image.end(),
                  buf.begin() + static_cast<std::ptrdiff_t>(p + kPageWriteHeaderSize +
                                                            before_image.size()));
    } else if (type == WalRecordType::Checkpoint) {
        endian::write_u64_le(buf, kWalRecordHeaderSize, checkpoint_lsn);
    }

    const std::size_t crc_offset = kWalRecordHeaderSize + payload_len;
    const std::uint32_t crc =
        crc32(std::span<const std::uint8_t>(buf.data(), crc_offset));
    endian::write_u32_le(buf, crc_offset, crc);
    return buf;
}

WalManager::~WalManager() {
    if (file_ != nullptr) {
        (void)std::fflush(file_);
        (void)std::fclose(file_);
        file_ = nullptr;
    }
}

WalManager::WalManager(WalManager&& other) noexcept
    : file_(std::exchange(other.file_, nullptr)),
      path_(std::move(other.path_)),
      next_lsn_(other.next_lsn_),
      buffered_lsn_(other.buffered_lsn_),
      flushed_lsn_(other.flushed_lsn_) {}

WalManager& WalManager::operator=(WalManager&& other) noexcept {
    if (this != &other) {
        if (file_ != nullptr) {
            (void)std::fclose(file_);
        }
        file_ = std::exchange(other.file_, nullptr);
        path_ = std::move(other.path_);
        next_lsn_ = other.next_lsn_;
        buffered_lsn_ = other.buffered_lsn_;
        flushed_lsn_ = other.flushed_lsn_;
    }
    return *this;
}

Result<WalManager> WalManager::open_or_create(const std::filesystem::path& wal_path,
                                              Lsn initial_lsn) {
    if (wal_path.empty()) {
        return make_error(ErrorCode::InvalidArgument, "WAL file path must not be empty");
    }

    std::error_code ec;
    if (wal_path.has_parent_path()) {
        std::filesystem::create_directories(wal_path.parent_path(), ec);
    }

    Lsn start_lsn = initial_lsn;
    if (!std::filesystem::exists(wal_path, ec)) {
        std::FILE* fp = open_wal_binary(wal_path, "wb+");
        if (fp == nullptr) {
            return make_error(ErrorCode::WalError, "Failed to create WAL file", wal_path.string());
        }
        WalHeader hdr;
        hdr.checkpoint_lsn = start_lsn;
        const auto hdr_bytes = hdr.encode();
        const std::size_t n = std::fwrite(hdr_bytes.data(), 1, hdr_bytes.size(), fp);
        if (n != hdr_bytes.size() || !sync_wal_file(fp)) {
            (void)std::fclose(fp);
            return make_error(ErrorCode::WalError, "Failed to initialize WAL header");
        }
        (void)std::fclose(fp);
    } else {
        auto scan = scan_file(wal_path);
        if (!scan.ok()) {
            return scan.error();
        }
        start_lsn = std::max(start_lsn, std::max(scan.value().header.checkpoint_lsn,
                                                 scan.value().max_lsn));
    }

    std::FILE* fp = open_wal_binary(wal_path, "ab+");
    if (fp == nullptr) {
        return make_error(ErrorCode::WalError, "Failed to open WAL file for append",
                          wal_path.string());
    }

    WalManager mgr;
    mgr.file_ = fp;
    mgr.path_ = wal_path;
    mgr.next_lsn_ = start_lsn;
    mgr.buffered_lsn_ = start_lsn;
    mgr.flushed_lsn_ = start_lsn;
    return mgr;
}

Result<WalScanResult> WalManager::scan_file(const std::filesystem::path& wal_path) {
    std::error_code ec;
    if (!std::filesystem::exists(wal_path, ec)) {
        return make_error(ErrorCode::FileNotFound, "WAL file does not exist", wal_path.string());
    }

    const std::uintmax_t file_sz_u = std::filesystem::file_size(wal_path, ec);
    if (ec) {
        return make_error(ErrorCode::WalError, "Failed to query WAL file size", ec.message());
    }
    if (file_sz_u < kWalHeaderSize) {
        return make_error(ErrorCode::CorruptWal, "WAL file smaller than 32-byte header");
    }

    std::ifstream in(wal_path, std::ios::binary);
    if (!in.is_open()) {
        return make_error(ErrorCode::WalError, "Failed to open WAL file", wal_path.string());
    }
    std::vector<std::uint8_t> raw(static_cast<std::size_t>(file_sz_u));
    std::vector<char> chars(raw.size());
    in.read(chars.data(), static_cast<std::streamsize>(chars.size()));
    if (!in || static_cast<std::size_t>(in.gcount()) != raw.size()) {
        return make_error(ErrorCode::WalError, "Short read scanning WAL file");
    }
    for (std::size_t i = 0; i < raw.size(); ++i) {
        raw[i] = static_cast<std::uint8_t>(chars[i]);
    }

    auto hdr_res = WalHeader::decode(raw);
    if (!hdr_res.ok()) {
        return hdr_res.error();
    }

    WalScanResult res;
    res.header = hdr_res.value();
    res.max_lsn = res.header.checkpoint_lsn;

    std::size_t offset = kWalHeaderSize;
    while (offset < raw.size()) {
        const std::size_t remaining = raw.size() - offset;
        if (remaining < kWalRecordHeaderSize + kWalRecordCrcSize) {
            // Incomplete trailing header/record -> torn tail write.
            res.truncated_tail = true;
            break;
        }

        const auto rec_span = std::span<const std::uint8_t>(raw).subspan(offset);
        if (!std::equal(kWalRecordMagic.begin(), kWalRecordMagic.end(), rec_span.begin())) {
            // Non-magic bytes: if further non-tail bytes exist, report interior corruption.
            return make_error(ErrorCode::CorruptWal,
                              "Invalid WAL record magic in log stream",
                              "offset=" + std::to_string(offset));
        }

        const std::uint16_t raw_type = endian::read_u16_le(rec_span, kRecType);
        const std::uint32_t payload_len = endian::read_u32_le(rec_span, kRecPayloadLen);
        constexpr std::size_t kMaxPayloadBytes = kPageWriteHeaderSize + (2U * kPageSize);
        if (!is_valid_wal_record_type(raw_type) || payload_len > kMaxPayloadBytes) {
            // Check if this is at EOF vs interior.
            if (remaining <= kWalRecordHeaderSize + kWalRecordCrcSize) {
                res.truncated_tail = true;
                break;
            }
            return make_error(ErrorCode::CorruptWal, "Corrupt WAL record type or payload length",
                              "offset=" + std::to_string(offset));
        }

        const std::size_t total_len =
            kWalRecordHeaderSize + static_cast<std::size_t>(payload_len) + kWalRecordCrcSize;
        if (total_len > remaining) {
            // Truncated trailing record at EOF -> torn tail write.
            res.truncated_tail = true;
            break;
        }

        const std::size_t crc_offset = kWalRecordHeaderSize + payload_len;
        const std::uint32_t stored_crc = endian::read_u32_le(rec_span, crc_offset);
        const std::uint32_t actual_crc = crc32(rec_span.first(crc_offset));
        if (stored_crc != actual_crc) {
            if (offset + total_len == raw.size()) {
                // CRC failure strictly on the final trailing record -> torn tail write.
                res.truncated_tail = true;
                break;
            }
            return make_error(ErrorCode::CorruptWal, "WAL record CRC-32 mismatch in log interior",
                              "offset=" + std::to_string(offset));
        }

        WalRecord rec;
        rec.type = static_cast<WalRecordType>(raw_type);
        rec.lsn = endian::read_u64_le(rec_span, kRecLsn);
        rec.prev_lsn = endian::read_u64_le(rec_span, kRecPrevLsn);
        rec.txn_id = endian::read_u64_le(rec_span, kRecTxnId);

        const auto payload = rec_span.subspan(kWalRecordHeaderSize, payload_len);
        if (rec.type == WalRecordType::PageWrite) {
            if (payload.size() < kPageWriteHeaderSize) {
                return make_error(ErrorCode::CorruptWal, "PageWrite payload truncated");
            }
            rec.collection_id = endian::read_u64_le(payload, 0);
            rec.page_id = endian::read_u64_le(payload, 8);
            const std::uint32_t before_len = endian::read_u32_le(payload, 16);
            const std::uint32_t after_len = endian::read_u32_le(payload, 20);
            if ((before_len != 0U && before_len != kPageSize) || after_len != kPageSize ||
                kPageWriteHeaderSize + before_len + after_len != payload.size()) {
                return make_error(ErrorCode::CorruptWal, "Invalid PageWrite image lengths");
            }
            rec.before_image.assign(
                payload.begin() + static_cast<std::ptrdiff_t>(kPageWriteHeaderSize),
                payload.begin() + static_cast<std::ptrdiff_t>(kPageWriteHeaderSize + before_len));
            rec.after_image.assign(
                payload.begin() + static_cast<std::ptrdiff_t>(kPageWriteHeaderSize + before_len),
                payload.end());
        } else if (rec.type == WalRecordType::Checkpoint) {
            if (payload.size() != 8U) {
                return make_error(ErrorCode::CorruptWal, "Invalid Checkpoint payload length");
            }
            rec.checkpoint_lsn = endian::read_u64_le(payload, 0);
        }

        res.max_lsn = std::max(res.max_lsn, rec.lsn);
        res.max_txn_id = std::max(res.max_txn_id, rec.txn_id);
        res.records.push_back(std::move(rec));
        offset += total_len;
    }

    res.valid_bytes = offset;
    return res;
}

Status WalManager::truncate_tail(const std::filesystem::path& wal_path, std::size_t valid_bytes) {
    std::error_code ec;
    std::filesystem::resize_file(wal_path, valid_bytes, ec);
    if (ec) {
        return make_error(ErrorCode::WalError, "Failed to truncate torn WAL tail", ec.message());
    }
    return Status::success();
}

Result<Lsn> WalManager::append_record_internal(const WalRecord& rec) {
    if (file_ == nullptr) {
        return make_error(ErrorCode::WalError, "WAL is closed");
    }
    const auto encoded = rec.encode();
    const std::size_t written = std::fwrite(encoded.data(), 1, encoded.size(), file_);
    if (written != encoded.size()) {
        return make_error(ErrorCode::WalError, "Failed to write WAL record");
    }
    buffered_lsn_ = std::max(buffered_lsn_, rec.lsn);
    return rec.lsn;
}

Result<Lsn> WalManager::append_begin(TxnId txn_id) {
    WalRecord rec;
    rec.type = WalRecordType::Begin;
    rec.lsn = reserve_next_lsn();
    rec.prev_lsn = 0;
    rec.txn_id = txn_id;
    return append_record_internal(rec);
}

Result<Lsn> WalManager::append_page_write(TxnId txn_id, Lsn prev_lsn, std::uint64_t collection_id,
                                          PageId page_id,
                                          std::span<const std::uint8_t> before_image,
                                          std::span<const std::uint8_t> after_image) {
    const Lsn lsn = reserve_next_lsn();
    return append_page_write_with_lsn(lsn, txn_id, prev_lsn, collection_id, page_id, before_image,
                                      after_image);
}

Result<Lsn> WalManager::append_page_write_with_lsn(Lsn explicit_lsn, TxnId txn_id, Lsn prev_lsn,
                                                   std::uint64_t collection_id, PageId page_id,
                                                   std::span<const std::uint8_t> before_image,
                                                   std::span<const std::uint8_t> after_image) {
    if (explicit_lsn > next_lsn_) {
        next_lsn_ = explicit_lsn;
    }
    WalRecord rec;
    rec.type = WalRecordType::PageWrite;
    rec.lsn = explicit_lsn;
    rec.prev_lsn = prev_lsn;
    rec.txn_id = txn_id;
    rec.collection_id = collection_id;
    rec.page_id = page_id;
    rec.before_image.assign(before_image.begin(), before_image.end());
    rec.after_image.assign(after_image.begin(), after_image.end());
    return append_record_internal(rec);
}

Result<Lsn> WalManager::append_commit(TxnId txn_id, Lsn prev_lsn) {
    WalRecord rec;
    rec.type = WalRecordType::Commit;
    rec.lsn = reserve_next_lsn();
    rec.prev_lsn = prev_lsn;
    rec.txn_id = txn_id;
    return append_record_internal(rec);
}

Result<Lsn> WalManager::append_abort(TxnId txn_id, Lsn prev_lsn) {
    WalRecord rec;
    rec.type = WalRecordType::Abort;
    rec.lsn = reserve_next_lsn();
    rec.prev_lsn = prev_lsn;
    rec.txn_id = txn_id;
    return append_record_internal(rec);
}

Status WalManager::flush() {
    if (file_ == nullptr) {
        return make_error(ErrorCode::WalError, "WAL is closed");
    }
    if (!sync_wal_file(file_)) {
        return make_error(ErrorCode::WalError, "Failed to sync WAL to disk", path_.string());
    }
    flushed_lsn_ = buffered_lsn_;
    return Status::success();
}

Status WalManager::flush_up_to(Lsn target_lsn) {
    if (flushed_lsn_ >= target_lsn) {
        return Status::success();
    }
    return flush();
}

Status WalManager::reset_with_checkpoint(Lsn checkpoint_lsn, CrashPoint crash_point) {
    if (file_ == nullptr) {
        return make_error(ErrorCode::WalError, "WAL is closed");
    }

    const Lsn ckpt_rec_lsn = std::max(checkpoint_lsn, next_lsn_) + 1ULL;
    const std::filesystem::path tmp_path = path_.string() + ".tmp";
    {
        std::FILE* tmp_fp = open_wal_binary(tmp_path, "wb+");
        if (tmp_fp == nullptr) {
            return make_error(ErrorCode::WalError, "Failed to open temporary WAL checkpoint file");
        }
        WalHeader hdr;
        hdr.checkpoint_lsn = ckpt_rec_lsn;
        const auto hdr_bytes = hdr.encode();

        WalRecord ckpt;
        ckpt.type = WalRecordType::Checkpoint;
        ckpt.lsn = ckpt_rec_lsn;
        ckpt.prev_lsn = 0;
        ckpt.txn_id = 0;
        ckpt.checkpoint_lsn = ckpt_rec_lsn;
        const auto rec_bytes = ckpt.encode();

        const bool ok_w1 = std::fwrite(hdr_bytes.data(), 1, hdr_bytes.size(), tmp_fp) ==
                           hdr_bytes.size();
        const bool ok_w2 = std::fwrite(rec_bytes.data(), 1, rec_bytes.size(), tmp_fp) ==
                           rec_bytes.size();
        const bool ok_sync = sync_wal_file(tmp_fp);
        const bool ok_close = (std::fclose(tmp_fp) == 0);
        if (!ok_w1 || !ok_w2 || !ok_sync || !ok_close) {
            return make_error(ErrorCode::WalError, "Failed writing temporary WAL checkpoint file");
        }
    }

    if (crash_point == CrashPoint::DuringCheckpointBeforeWalReplace) {
        std::_Exit(99);
    }

    (void)std::fclose(file_);
    file_ = nullptr;

    std::error_code ec;
    std::filesystem::rename(tmp_path, path_, ec);
    if (ec) {
        return make_error(ErrorCode::WalError, "Failed to replace WAL during checkpoint",
                          ec.message());
    }

    file_ = open_wal_binary(path_, "ab+");
    if (file_ == nullptr) {
        return make_error(ErrorCode::WalError, "Failed to reopen WAL after checkpoint");
    }
    next_lsn_ = ckpt_rec_lsn;
    buffered_lsn_ = ckpt_rec_lsn;
    flushed_lsn_ = ckpt_rec_lsn;
    return Status::success();
}

Status WalManager::close() {
    if (file_ == nullptr) {
        return Status::success();
    }
    const bool ok_sync = sync_wal_file(file_);
    const int rc = std::fclose(file_);
    file_ = nullptr;
    if (!ok_sync || rc != 0) {
        return make_error(ErrorCode::WalError, "Failed to flush or close WAL file");
    }
    flushed_lsn_ = buffered_lsn_;
    return Status::success();
}

}  // namespace nexus

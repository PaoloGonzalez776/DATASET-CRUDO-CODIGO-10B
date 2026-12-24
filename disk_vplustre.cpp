// disk_bplustree.cpp
// B+Tree persistente en disco con Buffer Pool LRU (C++20, cero dependencias).
//
// Características de nivel senior:
//   - Páginas fijas de 4096 bytes en little-endian explícito (sin padding UB)
//   - Integridad CRC32 IEEE por página verificada en cada lectura desde disco
//   - BufferPoolManager con LRU estrictamente O(1) solo sobre frames desanclados
//   - PageGuard RAII solo-movible (previene fugas de pin_count y dirty tracking)
//   - MetaPage (página 0) aislada del LRU: flush escribe datos -> fsync -> meta -> fsync
//   - Free-list persistente de páginas recicladas (sin fuga de espacio en disco)
//   - Splits, borrows (izq/der), merges (izq/der) y colapso de raíz en hojas e internos
//   - Lista doblemente enlazada de hojas para range scans O(log N + K)
//   - Política fail-closed (healthy_ = false) si falla una mutación estructural por E/S
//   - Validador exhaustivo de invariantes (orden, cotas, ocupación, altura y fugas)

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <limits>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(_WIN32)
  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #include <windows.h>
#else
  #include <cerrno>
  #include <fcntl.h>
  #include <sys/stat.h>
  #include <unistd.h>
#endif

namespace bpt {

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// 1. Constantes de formato binario en disco (4 KiB por página)
// ---------------------------------------------------------------------------
using PageId = std::uint32_t;
using Key = std::int64_t;
using Value = std::uint64_t;
using PageBuf = std::array<std::uint8_t, 4096>;

inline constexpr std::size_t kPageSize = 4096u;
inline constexpr std::size_t kHeaderSize = 32u;
inline constexpr std::size_t kLeafEntrySize = 16u;     // int64 key + uint64 val
inline constexpr std::size_t kInternalEntrySize = 12u; // int64 key + uint32 right_child

inline constexpr std::uint32_t kMaxLeafKeys =
    static_cast<std::uint32_t>((kPageSize - kHeaderSize) / kLeafEntrySize); // 254
inline constexpr std::uint32_t kMaxInternalKeys =
    static_cast<std::uint32_t>((kPageSize - kHeaderSize) / kInternalEntrySize); // 338

inline constexpr PageId kMetaPageId = 0u;
inline constexpr PageId kInvalidPage = std::numeric_limits<PageId>::max();
inline constexpr std::array<std::uint8_t, 4> kPageMagic = {'B', 'P', 'T', '1'};
inline constexpr std::uint32_t kFormatVersion = 1u;
inline constexpr std::size_t kMaxTreeDepth = 64u;

// Offsets dentro de la cabecera común de 32 bytes.
inline constexpr std::size_t kOffMagic = 0u;      // 4B
inline constexpr std::size_t kOffType = 4u;       // 1B (5..7 reservados en 0)
inline constexpr std::size_t kOffPageId = 8u;     // 4B
inline constexpr std::size_t kOffCrc32 = 12u;     // 4B
inline constexpr std::size_t kOffNumKeys = 16u;   // 4B
inline constexpr std::size_t kOffAuxA = 20u;      // 4B (Leaf: next_leaf | Free: next_free)
inline constexpr std::size_t kOffAuxB = 24u;      // 4B (Leaf: prev_leaf | Internal: child[0])
inline constexpr std::size_t kOffReserved2 = 28u; // 4B

enum class PageType : std::uint8_t {
    Free = 0,
    Meta = 1,
    Internal = 2,
    Leaf = 3
};

// ---------------------------------------------------------------------------
// 2. Tipos de estado y resultado explícitos (estilo C++20)
// ---------------------------------------------------------------------------
enum class StatusCode : std::uint8_t {
    Ok = 0,
    NotFound,
    InvalidArgument,
    Corruption,
    IoError,
    BufferPoolFull,
    Unhealthy
};

struct Status {
    StatusCode code{StatusCode::Ok};
    std::string message{};

    [[nodiscard]] bool ok() const noexcept { return code == StatusCode::Ok; }

    static Status Ok() { return Status{}; }
    static Status Error(StatusCode c, std::string msg) {
        return Status{c, std::move(msg)};
    }
};

template <typename T>
struct Result {
    Status status{};
    std::optional<T> value{};

    [[nodiscard]] bool ok() const noexcept { return status.ok(); }

    static Result<T> Ok(T v) { return Result<T>{Status::Ok(), std::move(v)}; }
    static Result<T> Error(StatusCode c, std::string msg) {
        return Result<T>{Status::Error(c, std::move(msg)), std::nullopt};
    }
};

// ---------------------------------------------------------------------------
// 3. Codificación little-endian portátil + CRC32 IEEE 802.3 constexpr
// ---------------------------------------------------------------------------
inline void write_u32_le(std::uint8_t* dst, std::uint32_t v) noexcept {
    dst[0] = static_cast<std::uint8_t>(v & 0xFFu);
    dst[1] = static_cast<std::uint8_t>((v >> 8u) & 0xFFu);
    dst[2] = static_cast<std::uint8_t>((v >> 16u) & 0xFFu);
    dst[3] = static_cast<std::uint8_t>((v >> 24u) & 0xFFu);
}

[[nodiscard]] inline std::uint32_t read_u32_le(const std::uint8_t* src) noexcept {
    return static_cast<std::uint32_t>(src[0]) |
           (static_cast<std::uint32_t>(src[1]) << 8u) |
           (static_cast<std::uint32_t>(src[2]) << 16u) |
           (static_cast<std::uint32_t>(src[3]) << 24u);
}

inline void write_u64_le(std::uint8_t* dst, std::uint64_t v) noexcept {
    for (std::uint32_t i = 0u; i < 8u; ++i) {
        dst[i] = static_cast<std::uint8_t>((v >> (i * 8u)) & 0xFFu);
    }
}

[[nodiscard]] inline std::uint64_t read_u64_le(const std::uint8_t* src) noexcept {
    std::uint64_t out = 0u;
    for (std::uint32_t i = 0u; i < 8u; ++i) {
        out |= static_cast<std::uint64_t>(src[i]) << (i * 8u);
    }
    return out;
}

inline void write_i64_le(std::uint8_t* dst, std::int64_t v) noexcept {
    std::uint64_t bits = 0u;
    std::memcpy(&bits, &v, sizeof(bits));
    write_u64_le(dst, bits);
}

[[nodiscard]] inline std::int64_t read_i64_le(const std::uint8_t* src) noexcept {
    const std::uint64_t bits = read_u64_le(src);
    std::int64_t out = 0;
    std::memcpy(&out, &bits, sizeof(out));
    return out;
}

constexpr std::array<std::uint32_t, 256> make_crc32_table() noexcept {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t i = 0u; i < 256u; ++i) {
        std::uint32_t c = i;
        for (int b = 0; b < 8; ++b) {
            c = (c & 1u) ? (0xEDB88320u ^ (c >> 1u)) : (c >> 1u);
        }
        table[i] = c;
    }
    return table;
}

inline constexpr auto kCrc32Table = make_crc32_table();

[[nodiscard]] inline std::uint32_t crc32_update(
    std::uint32_t crc, const std::uint8_t* data, std::size_t len) noexcept {
    for (std::size_t i = 0u; i < len; ++i) {
        crc = kCrc32Table[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8u);
    }
    return crc;
}

[[nodiscard]] inline std::uint32_t compute_page_crc(const PageBuf& buf) noexcept {
    std::uint32_t c = 0xFFFFFFFFu;
    c = crc32_update(c, buf.data(), kOffCrc32);
    c = crc32_update(
        c, buf.data() + kOffCrc32 + 4u, kPageSize - (kOffCrc32 + 4u));
    return c ^ 0xFFFFFFFFu;
}

inline void seal_page(PageBuf& buf) noexcept {
    write_u32_le(buf.data() + kOffCrc32, compute_page_crc(buf));
}

inline void init_page_header(PageBuf& buf, PageType type, PageId pid) noexcept {
    buf.fill(0u);
    std::memcpy(buf.data() + kOffMagic, kPageMagic.data(), kPageMagic.size());
    buf[kOffType] = static_cast<std::uint8_t>(type);
    write_u32_le(buf.data() + kOffPageId, pid);
    write_u32_le(buf.data() + kOffAuxA, kInvalidPage);
    write_u32_le(buf.data() + kOffAuxB, kInvalidPage);
    write_u32_le(buf.data() + kOffReserved2, 0u);
}

[[nodiscard]] inline PageType page_type(const PageBuf& buf) noexcept {
    return static_cast<PageType>(buf[kOffType]);
}

[[nodiscard]] inline std::uint32_t page_num_keys(const PageBuf& buf) noexcept {
    return read_u32_le(buf.data() + kOffNumKeys);
}

inline void page_set_num_keys(PageBuf& buf, std::uint32_t n) noexcept {
    write_u32_le(buf.data() + kOffNumKeys, n);
}

[[nodiscard]] inline PageId page_aux_a(const PageBuf& buf) noexcept {
    return read_u32_le(buf.data() + kOffAuxA);
}

inline void page_set_aux_a(PageBuf& buf, PageId v) noexcept {
    write_u32_le(buf.data() + kOffAuxA, v);
}

[[nodiscard]] inline PageId page_aux_b(const PageBuf& buf) noexcept {
    return read_u32_le(buf.data() + kOffAuxB);
}

inline void page_set_aux_b(PageBuf& buf, PageId v) noexcept {
    write_u32_le(buf.data() + kOffAuxB, v);
}

[[nodiscard]] inline Status verify_page_envelope(
    const PageBuf& buf, PageId expected_pid) {
    if (std::memcmp(buf.data() + kOffMagic, kPageMagic.data(), kPageMagic.size()) != 0) {
        return Status::Error(StatusCode::Corruption, "Magic de página inválido.");
    }
    if (buf[5] != 0u || buf[6] != 0u || buf[7] != 0u ||
        read_u32_le(buf.data() + kOffReserved2) != 0u) {
        return Status::Error(StatusCode::Corruption, "Bytes reservados no nulos en página.");
    }
    const std::uint8_t raw_type = buf[kOffType];
    if (raw_type > static_cast<std::uint8_t>(PageType::Leaf)) {
        return Status::Error(StatusCode::Corruption, "Tipo de página desconocido.");
    }
    if (read_u32_le(buf.data() + kOffPageId) != expected_pid) {
        return Status::Error(StatusCode::Corruption, "page_id almacenado no coincide.");
    }
    if (read_u32_le(buf.data() + kOffCrc32) != compute_page_crc(buf)) {
        return Status::Error(StatusCode::Corruption, "Checksum CRC32 de página inválido.");
    }
    return Status::Ok();
}

// ---------------------------------------------------------------------------
// 4. Acceso binario tipado a nodos Leaf e Internal
// ---------------------------------------------------------------------------
[[nodiscard]] inline Key leaf_key(const PageBuf& buf, std::uint32_t i) noexcept {
    return read_i64_le(buf.data() + kHeaderSize + static_cast<std::size_t>(i) * kLeafEntrySize);
}

[[nodiscard]] inline Value leaf_val(const PageBuf& buf, std::uint32_t i) noexcept {
    return read_u64_le(
        buf.data() + kHeaderSize + static_cast<std::size_t>(i) * kLeafEntrySize + 8u);
}

inline void leaf_set_entry(PageBuf& buf, std::uint32_t i, Key k, Value v) noexcept {
    std::uint8_t* ptr =
        buf.data() + kHeaderSize + static_cast<std::size_t>(i) * kLeafEntrySize;
    write_i64_le(ptr, k);
    write_u64_le(ptr + 8u, v);
}

inline void leaf_set_val(PageBuf& buf, std::uint32_t i, Value v) noexcept {
    write_u64_le(
        buf.data() + kHeaderSize + static_cast<std::size_t>(i) * kLeafEntrySize + 8u, v);
}

[[nodiscard]] inline std::uint32_t leaf_find_pos(
    const PageBuf& buf, std::uint32_t n, Key key) noexcept {
    std::uint32_t lo = 0u;
    std::uint32_t hi = n;
    while (lo < hi) {
        const std::uint32_t mid = lo + (hi - lo) / 2u;
        if (leaf_key(buf, mid) < key) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    return lo;
}

inline void leaf_insert_at(
    PageBuf& buf, std::uint32_t n, std::uint32_t pos, Key k, Value v) noexcept {
    if (pos < n) {
        std::uint8_t* src =
            buf.data() + kHeaderSize + static_cast<std::size_t>(pos) * kLeafEntrySize;
        std::memmove(
            src + kLeafEntrySize, src, static_cast<std::size_t>(n - pos) * kLeafEntrySize);
    }
    leaf_set_entry(buf, pos, k, v);
    page_set_num_keys(buf, n + 1u);
}

inline void leaf_erase_at(PageBuf& buf, std::uint32_t n, std::uint32_t pos) noexcept {
    if (pos + 1u < n) {
        std::uint8_t* dst =
            buf.data() + kHeaderSize + static_cast<std::size_t>(pos) * kLeafEntrySize;
        std::memmove(
            dst, dst + kLeafEntrySize, static_cast<std::size_t>(n - pos - 1u) * kLeafEntrySize);
    }
    page_set_num_keys(buf, n - 1u);
}

[[nodiscard]] inline Key internal_key(const PageBuf& buf, std::uint32_t i) noexcept {
    return read_i64_le(buf.data() + kHeaderSize + static_cast<std::size_t>(i) * kInternalEntrySize);
}

inline void internal_set_key(PageBuf& buf, std::uint32_t i, Key k) noexcept {
    write_i64_le(buf.data() + kHeaderSize + static_cast<std::size_t>(i) * kInternalEntrySize, k);
}

[[nodiscard]] inline PageId internal_child(const PageBuf& buf, std::uint32_t i) noexcept {
    if (i == 0u) {
        return page_aux_b(buf);
    }
    return read_u32_le(
        buf.data() + kHeaderSize + static_cast<std::size_t>(i - 1u) * kInternalEntrySize + 8u);
}

inline void internal_set_child(PageBuf& buf, std::uint32_t i, PageId pid) noexcept {
    if (i == 0u) {
        page_set_aux_b(buf, pid);
        return;
    }
    write_u32_le(
        buf.data() + kHeaderSize + static_cast<std::size_t>(i - 1u) * kInternalEntrySize + 8u,
        pid);
}

inline void internal_set_pair(PageBuf& buf, std::uint32_t i, Key k, PageId right_child) noexcept {
    std::uint8_t* ptr =
        buf.data() + kHeaderSize + static_cast<std::size_t>(i) * kInternalEntrySize;
    write_i64_le(ptr, k);
    write_u32_le(ptr + 8u, right_child);
}

// upper_bound: children[0] < keys[0] <= children[1] < keys[1] <= ...
[[nodiscard]] inline std::uint32_t internal_find_child_idx(
    const PageBuf& buf, std::uint32_t n, Key key) noexcept {
    std::uint32_t lo = 0u;
    std::uint32_t hi = n;
    while (lo < hi) {
        const std::uint32_t mid = lo + (hi - lo) / 2u;
        if (internal_key(buf, mid) <= key) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    return lo;
}

inline void internal_insert_at(
    PageBuf& buf, std::uint32_t n, std::uint32_t key_pos, Key sep, PageId right_child) noexcept {
    if (key_pos < n) {
        std::uint8_t* src =
            buf.data() + kHeaderSize + static_cast<std::size_t>(key_pos) * kInternalEntrySize;
        std::memmove(
            src + kInternalEntrySize, src,
            static_cast<std::size_t>(n - key_pos) * kInternalEntrySize);
    }
    internal_set_pair(buf, key_pos, sep, right_child);
    page_set_num_keys(buf, n + 1u);
}

inline void internal_erase_at(PageBuf& buf, std::uint32_t n, std::uint32_t key_pos) noexcept {
    if (key_pos + 1u < n) {
        std::uint8_t* dst =
            buf.data() + kHeaderSize + static_cast<std::size_t>(key_pos) * kInternalEntrySize;
        std::memmove(
            dst, dst + kInternalEntrySize,
            static_cast<std::size_t>(n - key_pos - 1u) * kInternalEntrySize);
    }
    page_set_num_keys(buf, n - 1u);
}

// ---------------------------------------------------------------------------
// 5. DiskManager: E/S nativa de páginas fijas con fsync (POSIX y Win32)
// ---------------------------------------------------------------------------
class DiskManager {
public:
    DiskManager(const DiskManager&) = delete;
    DiskManager& operator=(const DiskManager&) = delete;
    DiskManager(DiskManager&&) = delete;
    DiskManager& operator=(DiskManager&&) = delete;

    ~DiskManager() noexcept { close(); }

    static Result<std::unique_ptr<DiskManager>> open(const fs::path& path) {
        std::unique_ptr<DiskManager> dm(new DiskManager());
        Status st = dm->open_native(path);
        if (!st.ok()) {
            return Result<std::unique_ptr<DiskManager>>::Error(st.code, std::move(st.message));
        }
        return Result<std::unique_ptr<DiskManager>>::Ok(std::move(dm));
    }

    [[nodiscard]] std::uint32_t page_count() const noexcept { return page_count_; }
    [[nodiscard]] std::uint64_t read_ops() const noexcept { return read_ops_; }
    [[nodiscard]] std::uint64_t write_ops() const noexcept { return write_ops_; }

    Status read_page(PageId pid, PageBuf& out) {
        if (pid >= page_count_) {
            return Status::Error(StatusCode::IoError, "Lectura de página fuera de EOF.");
        }
        const std::uint64_t offset = static_cast<std::uint64_t>(pid) * kPageSize;
        Status st = seek_abs(offset);
        if (!st.ok()) {
            return st;
        }
        st = read_exact(out.data(), kPageSize);
        if (!st.ok()) {
            return st;
        }
        ++read_ops_;
        return Status::Ok();
    }

    Status write_page(PageId pid, const PageBuf& data) {
        const std::uint64_t offset = static_cast<std::uint64_t>(pid) * kPageSize;
        Status st = seek_abs(offset);
        if (!st.ok()) {
            return st;
        }
        st = write_all(data.data(), kPageSize);
        if (!st.ok()) {
            return st;
        }
        if (pid >= page_count_) {
            page_count_ = pid + 1u;
        }
        ++write_ops_;
        return Status::Ok();
    }

    Status sync() {
#if defined(_WIN32)
        if (!::FlushFileBuffers(handle_)) {
            return Status::Error(StatusCode::IoError, "FlushFileBuffers falló: " + last_err());
        }
        return Status::Ok();
#else
        while (::fsync(handle_) != 0) {
            if (errno == EINTR) {
                continue;
            }
            return Status::Error(StatusCode::IoError, "fsync falló: " + last_err(errno));
        }
        return Status::Ok();
#endif
    }

private:
    DiskManager() noexcept = default;

    void close() noexcept {
#if defined(_WIN32)
        if (handle_ != INVALID_HANDLE_VALUE) {
            ::CloseHandle(handle_);
            handle_ = INVALID_HANDLE_VALUE;
        }
#else
        if (handle_ >= 0) {
            ::close(handle_);
            handle_ = -1;
        }
#endif
    }

#if defined(_WIN32)
    static std::string last_err() {
        return std::system_category().message(static_cast<int>(::GetLastError()));
    }

    Status open_native(const fs::path& path) {
        handle_ = ::CreateFileW(
            path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ,
            nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle_ == INVALID_HANDLE_VALUE) {
            return Status::Error(StatusCode::IoError, "CreateFileW falló: " + last_err());
        }
        LARGE_INTEGER sz{};
        if (!::GetFileSizeEx(handle_, &sz) || sz.QuadPart < 0) {
            return Status::Error(StatusCode::IoError, "GetFileSizeEx falló: " + last_err());
        }
        const auto bytes = static_cast<std::uint64_t>(sz.QuadPart);
        if ((bytes % kPageSize) != 0u) {
            return Status::Error(StatusCode::Corruption, "Tamaño de archivo no múltiplo de 4096.");
        }
        if ((bytes / kPageSize) >= kInvalidPage) {
            return Status::Error(StatusCode::Corruption, "Archivo excede límite de PageId.");
        }
        page_count_ = static_cast<std::uint32_t>(bytes / kPageSize);
        return Status::Ok();
    }

    Status seek_abs(std::uint64_t offset) {
        if (offset > static_cast<std::uint64_t>(std::numeric_limits<LONGLONG>::max())) {
            return Status::Error(StatusCode::InvalidArgument, "Offset fuera de rango.");
        }
        LARGE_INTEGER pos{};
        pos.QuadPart = static_cast<LONGLONG>(offset);
        if (!::SetFilePointerEx(handle_, pos, nullptr, FILE_BEGIN)) {
            return Status::Error(StatusCode::IoError, "SetFilePointerEx falló: " + last_err());
        }
        return Status::Ok();
    }

    Status read_exact(std::uint8_t* dst, std::size_t len) {
        std::size_t total = 0u;
        while (total < len) {
            DWORD got = 0u;
            if (!::ReadFile(
                    handle_, dst + total, static_cast<DWORD>(len - total), &got, nullptr)) {
                return Status::Error(StatusCode::IoError, "ReadFile falló: " + last_err());
            }
            if (got == 0u) {
                return Status::Error(StatusCode::Corruption, "EOF inesperado leyendo página.");
            }
            total += static_cast<std::size_t>(got);
        }
        return Status::Ok();
    }

    Status write_all(const std::uint8_t* src, std::size_t len) {
        std::size_t total = 0u;
        while (total < len) {
            DWORD written = 0u;
            if (!::WriteFile(
                    handle_, src + total, static_cast<DWORD>(len - total), &written, nullptr)) {
                return Status::Error(StatusCode::IoError, "WriteFile falló: " + last_err());
            }
            if (written == 0u) {
                return Status::Error(StatusCode::IoError, "WriteFile escribió 0 bytes.");
            }
            total += static_cast<std::size_t>(written);
        }
        return Status::Ok();
    }

    HANDLE handle_{INVALID_HANDLE_VALUE};
#else
    static std::string last_err(int err) {
        return std::generic_category().message(err);
    }

    Status open_native(const fs::path& path) {
#if defined(O_CLOEXEC)
        constexpr int kFlags = O_RDWR | O_CREAT | O_CLOEXEC;
#else
        constexpr int kFlags = O_RDWR | O_CREAT;
#endif
        handle_ = ::open(path.c_str(), kFlags, static_cast<mode_t>(0644));
        if (handle_ < 0) {
            return Status::Error(StatusCode::IoError, "open falló: " + last_err(errno));
        }
        struct stat st{};
        if (::fstat(handle_, &st) != 0 || st.st_size < 0) {
            return Status::Error(StatusCode::IoError, "fstat falló: " + last_err(errno));
        }
        const auto bytes = static_cast<std::uint64_t>(st.st_size);
        if ((bytes % kPageSize) != 0u) {
            return Status::Error(StatusCode::Corruption, "Tamaño de archivo no múltiplo de 4096.");
        }
        if ((bytes / kPageSize) >= kInvalidPage) {
            return Status::Error(StatusCode::Corruption, "Archivo excede límite de PageId.");
        }
        page_count_ = static_cast<std::uint32_t>(bytes / kPageSize);
        return Status::Ok();
    }

    Status seek_abs(std::uint64_t offset) {
        if (offset > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max())) {
            return Status::Error(StatusCode::InvalidArgument, "Offset fuera de rango.");
        }
        if (::lseek(handle_, static_cast<off_t>(offset), SEEK_SET) < 0) {
            return Status::Error(StatusCode::IoError, "lseek falló: " + last_err(errno));
        }
        return Status::Ok();
    }

    Status read_exact(std::uint8_t* dst, std::size_t len) {
        std::size_t total = 0u;
        while (total < len) {
            const ssize_t n = ::read(handle_, dst + total, len - total);
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return Status::Error(StatusCode::IoError, "read falló: " + last_err(errno));
            }
            if (n == 0) {
                return Status::Error(StatusCode::Corruption, "EOF inesperado leyendo página.");
            }
            total += static_cast<std::size_t>(n);
        }
        return Status::Ok();
    }

    Status write_all(const std::uint8_t* src, std::size_t len) {
        std::size_t total = 0u;
        while (total < len) {
            const ssize_t n = ::write(handle_, src + total, len - total);
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return Status::Error(StatusCode::IoError, "write falló: " + last_err(errno));
            }
            if (n == 0) {
                return Status::Error(StatusCode::IoError, "write devolvió 0 bytes.");
            }
            total += static_cast<std::size_t>(n);
        }
        return Status::Ok();
    }

    int handle_{-1};
#endif

    std::uint32_t page_count_{0u};
    std::uint64_t read_ops_{0u};
    std::uint64_t write_ops_{0u};
};

// ---------------------------------------------------------------------------
// 6. BufferPoolManager: LRU estrictamente O(1) con PageGuard RAII
// ---------------------------------------------------------------------------
struct PoolStats {
    std::size_t capacity_frames{0u};
    std::size_t pinned_frames{0u};
    std::size_t dirty_frames{0u};
    std::uint64_t hits{0u};
    std::uint64_t misses{0u};
    std::uint64_t evictions{0u};
    std::uint64_t disk_reads{0u};
    std::uint64_t disk_writes{0u};
};

class BufferPoolManager {
public:
    class PageGuard {
    public:
        PageGuard() noexcept = default;

        PageGuard(const PageGuard&) = delete;
        PageGuard& operator=(const PageGuard&) = delete;

        PageGuard(PageGuard&& other) noexcept
            : pool_(other.pool_),
              frame_idx_(other.frame_idx_),
              pid_(other.pid_),
              dirty_(other.dirty_) {
            other.pool_ = nullptr;
            other.pid_ = kInvalidPage;
            other.dirty_ = false;
        }

        PageGuard& operator=(PageGuard&& other) noexcept {
            if (this != &other) {
                release();
                pool_ = other.pool_;
                frame_idx_ = other.frame_idx_;
                pid_ = other.pid_;
                dirty_ = other.dirty_;
                other.pool_ = nullptr;
                other.pid_ = kInvalidPage;
                other.dirty_ = false;
            }
            return *this;
        }

        ~PageGuard() noexcept { release(); }

        [[nodiscard]] explicit operator bool() const noexcept { return pool_ != nullptr; }
        [[nodiscard]] PageId page_id() const noexcept { return pid_; }

        [[nodiscard]] PageBuf& data() noexcept {
            return pool_->frames_[frame_idx_].data;
        }

        [[nodiscard]] const PageBuf& data() const noexcept {
            return pool_->frames_[frame_idx_].data;
        }

        void mark_dirty() noexcept { dirty_ = true; }

        void release() noexcept {
            if (pool_ != nullptr) {
                pool_->unpin_frame(frame_idx_, dirty_);
                pool_ = nullptr;
                pid_ = kInvalidPage;
                dirty_ = false;
            }
        }

    private:
        friend class BufferPoolManager;

        PageGuard(BufferPoolManager* pool, std::size_t frame_idx, PageId pid) noexcept
            : pool_(pool), frame_idx_(frame_idx), pid_(pid), dirty_(false) {}

        BufferPoolManager* pool_{nullptr};
        std::size_t frame_idx_{0u};
        PageId pid_{kInvalidPage};
        bool dirty_{false};
    };

    BufferPoolManager(DiskManager& disk, std::size_t capacity_frames)
        : disk_(disk), frames_(capacity_frames) {
        if (capacity_frames < 4u) {
            throw std::invalid_argument("capacity_frames debe ser al menos 4.");
        }
        free_frames_.reserve(capacity_frames);
        for (std::size_t i = capacity_frames; i > 0u; --i) {
            free_frames_.push_back(i - 1u);
        }
    }

    BufferPoolManager(const BufferPoolManager&) = delete;
    BufferPoolManager& operator=(const BufferPoolManager&) = delete;
    BufferPoolManager(BufferPoolManager&&) = delete;
    BufferPoolManager& operator=(BufferPoolManager&&) = delete;

    [[nodiscard]] Result<PageGuard> fetch_page(PageId pid) {
        if (pid == kInvalidPage || pid == kMetaPageId) {
            return Result<PageGuard>::Error(
                StatusCode::InvalidArgument, "PageId inválido para BufferPoolManager.");
        }

        if (auto it = page_table_.find(pid); it != page_table_.end()) {
            const std::size_t fidx = it->second;
            Frame& fr = frames_[fidx];
            if (fr.pin_count == 0u) {
                lru_list_.erase(fr.lru_it);
                fr.in_lru = false;
            }
            ++fr.pin_count;
            ++hits_;
            return Result<PageGuard>::Ok(PageGuard(this, fidx, pid));
        }

        ++misses_;
        auto victim_res = acquire_victim_frame();
        if (!victim_res.ok()) {
            return Result<PageGuard>::Error(victim_res.status.code, victim_res.status.message);
        }
        const std::size_t fidx = *victim_res.value;
        Frame& fr = frames_[fidx];

        Status st = disk_.read_page(pid, fr.data);
        if (st.ok()) {
            st = verify_page_envelope(fr.data, pid);
        }
        if (!st.ok()) {
            fr.pid = kInvalidPage;
            fr.pin_count = 0u;
            fr.dirty = false;
            free_frames_.push_back(fidx);
            return Result<PageGuard>::Error(st.code, std::move(st.message));
        }

        fr.pid = pid;
        fr.pin_count = 1u;
        fr.dirty = false;
        page_table_.emplace(pid, fidx);
        return Result<PageGuard>::Ok(PageGuard(this, fidx, pid));
    }

    // Instala un frame limpio para una página recién extendida (sin leer disco).
    [[nodiscard]] Result<PageGuard> create_page_frame(PageId pid, PageType type) {
        if (pid == kInvalidPage || pid == kMetaPageId) {
            return Result<PageGuard>::Error(
                StatusCode::InvalidArgument, "PageId inválido para nueva página.");
        }
        if (page_table_.contains(pid)) {
            return Result<PageGuard>::Error(
                StatusCode::Corruption, "PageId ya residente en BufferPoolManager.");
        }

        auto victim_res = acquire_victim_frame();
        if (!victim_res.ok()) {
            return Result<PageGuard>::Error(victim_res.status.code, victim_res.status.message);
        }
        const std::size_t fidx = *victim_res.value;
        Frame& fr = frames_[fidx];

        init_page_header(fr.data, type, pid);
        fr.pid = pid;
        fr.pin_count = 1u;
        fr.dirty = true;
        page_table_.emplace(pid, fidx);

        PageGuard guard(this, fidx, pid);
        guard.mark_dirty();
        return Result<PageGuard>::Ok(std::move(guard));
    }

    Status flush_all_dirty() {
        for (Frame& fr : frames_) {
            if (fr.pid != kInvalidPage && fr.dirty) {
                seal_page(fr.data);
                Status st = disk_.write_page(fr.pid, fr.data);
                if (!st.ok()) {
                    return st;
                }
                fr.dirty = false;
            }
        }
        return Status::Ok();
    }

    [[nodiscard]] PoolStats stats() const noexcept {
        std::size_t pinned = 0u;
        std::size_t dirty = 0u;
        for (const Frame& fr : frames_) {
            if (fr.pid != kInvalidPage) {
                if (fr.pin_count > 0u) {
                    ++pinned;
                }
                if (fr.dirty) {
                    ++dirty;
                }
            }
        }
        return PoolStats{
            .capacity_frames = frames_.size(),
            .pinned_frames = pinned,
            .dirty_frames = dirty,
            .hits = hits_,
            .misses = misses_,
            .evictions = evictions_,
            .disk_reads = disk_.read_ops(),
            .disk_writes = disk_.write_ops(),
        };
    }

private:
    struct Frame {
        PageBuf data{};
        PageId pid{kInvalidPage};
        std::size_t pin_count{0u};
        bool dirty{false};
        bool in_lru{false};
        std::list<std::size_t>::iterator lru_it{};
    };

    Result<std::size_t> acquire_victim_frame() {
        if (!free_frames_.empty()) {
            const std::size_t fidx = free_frames_.back();
            free_frames_.pop_back();
            return Result<std::size_t>::Ok(fidx);
        }

        if (lru_list_.empty()) {
            return Result<std::size_t>::Error(
                StatusCode::BufferPoolFull, "Todos los frames del buffer pool están anclados.");
        }

        const std::size_t fidx = lru_list_.back();
        Frame& fr = frames_[fidx];

        if (fr.dirty) {
            seal_page(fr.data);
            Status st = disk_.write_page(fr.pid, fr.data);
            if (!st.ok()) {
                // Garantía fuerte: el frame permanece intacto en LRU y page_table_.
                return Result<std::size_t>::Error(st.code, std::move(st.message));
            }
            fr.dirty = false;
        }

        lru_list_.pop_back();
        fr.in_lru = false;
        page_table_.erase(fr.pid);
        fr.pid = kInvalidPage;
        ++evictions_;
        return Result<std::size_t>::Ok(fidx);
    }

    void unpin_frame(std::size_t fidx, bool mark_dirty_flag) noexcept {
        Frame& fr = frames_[fidx];
        if (mark_dirty_flag) {
            fr.dirty = true;
        }
        if (fr.pin_count > 0u) {
            --fr.pin_count;
            if (fr.pin_count == 0u && !fr.in_lru) {
                lru_list_.push_front(fidx);
                fr.lru_it = lru_list_.begin();
                fr.in_lru = true;
            }
        }
    }

    DiskManager& disk_;
    std::vector<Frame> frames_;
    std::vector<std::size_t> free_frames_{};
    std::list<std::size_t> lru_list_{}; // Contiene únicamente frames con pin_count == 0.
    std::unordered_map<PageId, std::size_t> page_table_{};
    std::uint64_t hits_{0u};
    std::uint64_t misses_{0u};
    std::uint64_t evictions_{0u};
};

// ---------------------------------------------------------------------------
// 7. BPlusTree persistente con validación completa de invariantes
// ---------------------------------------------------------------------------
struct Options {
    std::size_t buffer_pool_frames{64u};
    std::uint32_t leaf_max_keys{kMaxLeafKeys};
    std::uint32_t internal_max_keys{kMaxInternalKeys};
};

struct TreeStats {
    std::uint64_t num_entries{0u};
    std::uint32_t tree_height{0u};
    std::uint32_t total_pages{0u};
    std::uint32_t free_pages{0u};
    PageId root_page_id{kInvalidPage};
    std::uint32_t leaf_max_keys{0u};
    std::uint32_t internal_max_keys{0u};
    PoolStats pool{};
};

class BPlusTree {
public:
    BPlusTree(const BPlusTree&) = delete;
    BPlusTree& operator=(const BPlusTree&) = delete;
    BPlusTree(BPlusTree&&) = delete;
    BPlusTree& operator=(BPlusTree&&) = delete;

    static Result<std::unique_ptr<BPlusTree>> open(
        const fs::path& path, Options opts = {}) {
        if (opts.buffer_pool_frames < 4u) {
            return Result<std::unique_ptr<BPlusTree>>::Error(
                StatusCode::InvalidArgument, "buffer_pool_frames debe ser al menos 4.");
        }
        if (opts.leaf_max_keys < 3u || opts.leaf_max_keys > kMaxLeafKeys) {
            return Result<std::unique_ptr<BPlusTree>>::Error(
                StatusCode::InvalidArgument, "leaf_max_keys fuera de rango [3, 254].");
        }
        if (opts.internal_max_keys < 3u || opts.internal_max_keys > kMaxInternalKeys) {
            return Result<std::unique_ptr<BPlusTree>>::Error(
                StatusCode::InvalidArgument, "internal_max_keys fuera de rango [3, 338].");
        }

        auto dm_res = DiskManager::open(path);
        if (!dm_res.ok()) {
            return Result<std::unique_ptr<BPlusTree>>::Error(
                dm_res.status.code, std::move(dm_res.status.message));
        }

        std::unique_ptr<BPlusTree> tree(
            new BPlusTree(std::move(*dm_res.value), opts));
        Status st = tree->init_or_load_meta(opts);
        if (!st.ok()) {
            return Result<std::unique_ptr<BPlusTree>>::Error(st.code, std::move(st.message));
        }
        return Result<std::unique_ptr<BPlusTree>>::Ok(std::move(tree));
    }

    // Acceso de bajo nivel solo para pruebas de estrés (ej. pin exhaustion).
    [[nodiscard]] BufferPoolManager& buffer_pool() noexcept { return pool_; }

    // Orden persistente estricto:
    //   1) flush páginas de datos -> 2) fsync -> 3) escribir MetaPage (pág 0) -> 4) fsync
    Status flush() {
        std::lock_guard<std::mutex> lock(mtx_);
        if (!healthy_) {
            return Status::Error(StatusCode::Unhealthy, "Árbol en estado no saludable.");
        }
        Status st = pool_.flush_all_dirty();
        if (!st.ok()) {
            return st;
        }
        st = disk_->sync();
        if (!st.ok()) {
            return st;
        }
        st = write_meta();
        if (!st.ok()) {
            return st;
        }
        return disk_->sync();
    }

    [[nodiscard]] Result<Value> get(Key key) {
        std::lock_guard<std::mutex> lock(mtx_);
        if (!healthy_) {
            return Result<Value>::Error(StatusCode::Unhealthy, "Árbol en estado no saludable.");
        }
        if (meta_.root_page_id == kInvalidPage) {
            return Result<Value>::Error(StatusCode::NotFound, "Clave no encontrada.");
        }

        auto leaf_res = find_leaf(key, nullptr);
        if (!leaf_res.ok()) {
            return Result<Value>::Error(leaf_res.status.code, leaf_res.status.message);
        }
        const PageBuf& buf = leaf_res.value->data();
        const std::uint32_t n = page_num_keys(buf);
        const std::uint32_t pos = leaf_find_pos(buf, n, key);
        if (pos < n && leaf_key(buf, pos) == key) {
            return Result<Value>::Ok(leaf_val(buf, pos));
        }
        return Result<Value>::Error(StatusCode::NotFound, "Clave no encontrada.");
    }

    // Inserta o actualiza (upsert). Devuelve Ok(true) si fue inserción nueva,
    // Ok(false) si actualizó una clave existente.
    Result<bool> upsert(Key key, Value value) {
        std::lock_guard<std::mutex> lock(mtx_);
        if (!healthy_) {
            return Result<bool>::Error(StatusCode::Unhealthy, "Árbol en estado no saludable.");
        }

        if (meta_.root_page_id == kInvalidPage) {
            auto root_res = allocate_page(PageType::Leaf);
            if (!root_res.ok()) {
                return Result<bool>::Error(root_res.status.code, root_res.status.message);
            }
            BufferPoolManager::PageGuard root = std::move(*root_res.value);
            leaf_set_entry(root.data(), 0u, key, value);
            page_set_num_keys(root.data(), 1u);
            root.mark_dirty();

            meta_.root_page_id = root.page_id();
            meta_.first_leaf_page_id = root.page_id();
            meta_.tree_height = 1u;
            meta_.num_entries = 1u;
            return Result<bool>::Ok(true);
        }

        std::vector<PathStep> path;
        auto leaf_res = find_leaf(key, &path);
        if (!leaf_res.ok()) {
            return Result<bool>::Error(leaf_res.status.code, leaf_res.status.message);
        }

        BufferPoolManager::PageGuard leaf = std::move(*leaf_res.value);
        const PageId left_id = leaf.page_id();
        const std::uint32_t n = page_num_keys(leaf.data());
        const std::uint32_t pos = leaf_find_pos(leaf.data(), n, key);

        if (pos < n && leaf_key(leaf.data(), pos) == key) {
            leaf_set_val(leaf.data(), pos, value);
            leaf.mark_dirty();
            return Result<bool>::Ok(false);
        }

        if (n < meta_.leaf_max_keys) {
            leaf_insert_at(leaf.data(), n, pos, key, value);
            leaf.mark_dirty();
            ++meta_.num_entries;
            return Result<bool>::Ok(true);
        }

        // Split de hoja lleno (temporal de M + 1 entradas).
        const std::uint32_t total = n + 1u;
        std::vector<Key> keys(total);
        std::vector<Value> vals(total);
        for (std::uint32_t i = 0u; i < pos; ++i) {
            keys[i] = leaf_key(leaf.data(), i);
            vals[i] = leaf_val(leaf.data(), i);
        }
        keys[pos] = key;
        vals[pos] = value;
        for (std::uint32_t i = pos; i < n; ++i) {
            keys[i + 1u] = leaf_key(leaf.data(), i);
            vals[i + 1u] = leaf_val(leaf.data(), i);
        }

        auto right_res = allocate_page(PageType::Leaf);
        if (!right_res.ok()) {
            return Result<bool>::Error(right_res.status.code, right_res.status.message);
        }
        BufferPoolManager::PageGuard right = std::move(*right_res.value);
        const PageId right_id = right.page_id();
        const PageId old_next = page_aux_a(leaf.data());

        // split_idx = ceil(M / 2) = (M + 1) / 2 -> ambas mitades cumplen min_leaf.
        const std::uint32_t split_idx = (meta_.leaf_max_keys + 1u) / 2u;
        for (std::uint32_t i = 0u; i < split_idx; ++i) {
            leaf_set_entry(leaf.data(), i, keys[i], vals[i]);
        }
        page_set_num_keys(leaf.data(), split_idx);
        page_set_aux_a(leaf.data(), right_id);

        const std::uint32_t right_count = total - split_idx;
        for (std::uint32_t i = 0u; i < right_count; ++i) {
            leaf_set_entry(right.data(), i, keys[split_idx + i], vals[split_idx + i]);
        }
        page_set_num_keys(right.data(), right_count);
        page_set_aux_a(right.data(), old_next);
        page_set_aux_b(right.data(), left_id);

        const Key promoted_key = keys[split_idx];
        leaf.mark_dirty();
        right.mark_dirty();
        leaf.release();
        right.release();

        if (old_next != kInvalidPage) {
            auto next_res = pool_.fetch_page(old_next);
            if (!next_res.ok()) {
                healthy_ = false;
                return Result<bool>::Error(next_res.status.code, next_res.status.message);
            }
            page_set_aux_b(next_res.value->data(), right_id);
            next_res.value->mark_dirty();
        }

        ++meta_.num_entries;
        Status st = insert_into_parent(path, left_id, promoted_key, right_id);
        if (!st.ok()) {
            healthy_ = false;
            return Result<bool>::Error(st.code, std::move(st.message));
        }
        return Result<bool>::Ok(true);
    }

    // Borra `key` manteniendo ocupación mínima, borrows, merges y colapso de raíz.
    Result<bool> erase(Key key) {
        std::lock_guard<std::mutex> lock(mtx_);
        if (!healthy_) {
            return Result<bool>::Error(StatusCode::Unhealthy, "Árbol en estado no saludable.");
        }
        if (meta_.root_page_id == kInvalidPage) {
            return Result<bool>::Ok(false);
        }

        std::vector<PathStep> path;
        auto leaf_res = find_leaf(key, &path);
        if (!leaf_res.ok()) {
            return Result<bool>::Error(leaf_res.status.code, leaf_res.status.message);
        }

        BufferPoolManager::PageGuard leaf = std::move(*leaf_res.value);
        const PageId leaf_id = leaf.page_id();
        const std::uint32_t n = page_num_keys(leaf.data());
        const std::uint32_t pos = leaf_find_pos(leaf.data(), n, key);
        if (pos >= n || leaf_key(leaf.data(), pos) != key) {
            return Result<bool>::Ok(false);
        }

        leaf_erase_at(leaf.data(), n, pos);
        leaf.mark_dirty();
        --meta_.num_entries;
        const std::uint32_t new_n = n - 1u;

        if (leaf_id == meta_.root_page_id) {
            if (new_n == 0u) {
                free_page(std::move(leaf));
                meta_.root_page_id = kInvalidPage;
                meta_.first_leaf_page_id = kInvalidPage;
                meta_.tree_height = 0u;
            }
            return Result<bool>::Ok(true);
        }

        if (new_n >= leaf_min_keys_) {
            return Result<bool>::Ok(true);
        }

        Status st = rebalance_leaf(path, std::move(leaf));
        if (!st.ok()) {
            healthy_ = false;
            return Result<bool>::Error(st.code, std::move(st.message));
        }
        return Result<bool>::Ok(true);
    }

    // Recorrido inclusivo [min_key, max_key] sobre la lista enlazada de hojas.
    [[nodiscard]] Result<std::vector<std::pair<Key, Value>>> range_scan(
        Key min_key, Key max_key, std::size_t limit = 0u) {
        std::lock_guard<std::mutex> lock(mtx_);
        if (!healthy_) {
            return Result<std::vector<std::pair<Key, Value>>>::Error(
                StatusCode::Unhealthy, "Árbol en estado no saludable.");
        }
        std::vector<std::pair<Key, Value>> out;
        if (min_key > max_key || meta_.root_page_id == kInvalidPage) {
            return Result<std::vector<std::pair<Key, Value>>>::Ok(std::move(out));
        }

        auto leaf_res = find_leaf(min_key, nullptr);
        if (!leaf_res.ok()) {
            return Result<std::vector<std::pair<Key, Value>>>::Error(
                leaf_res.status.code, leaf_res.status.message);
        }

        BufferPoolManager::PageGuard cur = std::move(*leaf_res.value);
        std::uint32_t idx = leaf_find_pos(cur.data(), page_num_keys(cur.data()), min_key);
        std::uint32_t visited_leaves = 0u;

        while (true) {
            if (++visited_leaves > meta_.total_pages) {
                return Result<std::vector<std::pair<Key, Value>>>::Error(
                    StatusCode::Corruption, "Ciclo detectado en lista de hojas.");
            }
            const PageBuf& buf = cur.data();
            if (page_type(buf) != PageType::Leaf) {
                return Result<std::vector<std::pair<Key, Value>>>::Error(
                    StatusCode::Corruption, "Puntero de hoja apunta a tipo inválido.");
            }
            const std::uint32_t n = page_num_keys(buf);
            while (idx < n) {
                const Key k = leaf_key(buf, idx);
                if (k > max_key) {
                    return Result<std::vector<std::pair<Key, Value>>>::Ok(std::move(out));
                }
                out.emplace_back(k, leaf_val(buf, idx));
                if (limit > 0u && out.size() >= limit) {
                    return Result<std::vector<std::pair<Key, Value>>>::Ok(std::move(out));
                }
                ++idx;
            }
            const PageId next_id = page_aux_a(buf);
            if (next_id == kInvalidPage) {
                break;
            }
            cur.release();
            auto next_res = pool_.fetch_page(next_id);
            if (!next_res.ok()) {
                return Result<std::vector<std::pair<Key, Value>>>::Error(
                    next_res.status.code, next_res.status.message);
            }
            cur = std::move(*next_res.value);
            idx = 0u;
        }
        return Result<std::vector<std::pair<Key, Value>>>::Ok(std::move(out));
    }

    // Validador integral de invariantes estructurales, de enlace y de páginas.
    [[nodiscard]] Status validate() {
        std::lock_guard<std::mutex> lock(mtx_);
        if (!healthy_) {
            return Status::Error(StatusCode::Unhealthy, "Árbol marcado no saludable.");
        }
        if (pool_.stats().pinned_frames != 0u) {
            return Status::Error(StatusCode::Corruption, "Fuga de frames anclados en reposo.");
        }
        if (meta_.total_pages == 0u) {
            return Status::Error(StatusCode::Corruption, "total_pages no puede ser 0.");
        }

        std::vector<std::uint8_t> seen(meta_.total_pages, 0u);
        seen[kMetaPageId] = 1u;

        // 1. Verificar cadena persistente de páginas libres.
        std::uint32_t free_seen = 0u;
        PageId free_cur = meta_.free_head_page_id;
        while (free_cur != kInvalidPage) {
            if (free_cur == kMetaPageId || free_cur >= meta_.total_pages) {
                return Status::Error(StatusCode::Corruption, "free_head/next_free fuera de rango.");
            }
            if (seen[free_cur] != 0u) {
                return Status::Error(StatusCode::Corruption, "Ciclo o página duplicada en free-list.");
            }
            seen[free_cur] = 2u;
            ++free_seen;
            auto g = pool_.fetch_page(free_cur);
            if (!g.ok()) {
                return g.status;
            }
            if (page_type(g.value->data()) != PageType::Free) {
                return Status::Error(StatusCode::Corruption, "Página en free-list no es PageType::Free.");
            }
            free_cur = page_aux_a(g.value->data());
        }
        if (free_seen != meta_.free_page_count) {
            return Status::Error(StatusCode::Corruption, "Discrepancia en free_page_count.");
        }

        // 2. Caso árbol vacío.
        if (meta_.root_page_id == kInvalidPage) {
            if (meta_.first_leaf_page_id != kInvalidPage ||
                meta_.num_entries != 0u ||
                meta_.tree_height != 0u) {
                return Status::Error(StatusCode::Corruption, "Metadatos inconsistentes en árbol vacío.");
            }
            if (1u + free_seen != meta_.total_pages) {
                return Status::Error(StatusCode::Corruption, "Páginas huérfanas en árbol vacío.");
            }
            return Status::Ok();
        }

        // 3. Validación recursiva de cotas [low, high), orden, altura y hojas.
        std::vector<PageId> dfs_leaves;
        std::uint64_t dfs_entries = 0u;
        std::uint32_t expected_leaf_depth = 0u;
        bool leaf_depth_set = false;

        Status st = validate_node(
            meta_.root_page_id, 1u, false, 0, false, 0,
            seen, dfs_leaves, dfs_entries, expected_leaf_depth, leaf_depth_set);
        if (!st.ok()) {
            return st;
        }
        if (expected_leaf_depth != meta_.tree_height || dfs_entries != meta_.num_entries) {
            return Status::Error(StatusCode::Corruption, "Altura o num_entries inconsistentes.");
        }

        // 4. Verificar lista doblemente enlazada de hojas vs orden DFS.
        if (dfs_leaves.empty() || dfs_leaves.front() != meta_.first_leaf_page_id) {
            return Status::Error(StatusCode::Corruption, "first_leaf_page_id incorrecto.");
        }
        PageId prev_id = kInvalidPage;
        for (std::size_t i = 0u; i < dfs_leaves.size(); ++i) {
            auto g
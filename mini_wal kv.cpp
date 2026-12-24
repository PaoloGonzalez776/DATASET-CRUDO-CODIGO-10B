// mini_wal_kv.cpp
// Motor clave-valor persistente y tolerante a caídas (C++20, cero dependencias).
// Características:
//   - Framing binario explícito en little-endian con magic y versión
//   - Integridad CRC32 (IEEE 802.3) calculado en compile-time (constexpr)
//   - Write-Ahead Log (WAL) con LSN monótono (seq) y lotes atómicos (WriteBatch)
//   - Recuperación con política explícita: Strict vs TruncateTail
//   - Replay idempotente respecto al snapshot (soporta crash tras rename)
//   - Compactación atómica (archivo .tmp -> fsync -> rename -> sync_dir)
//   - Capa RAII de E/S durable nativa (POSIX y Win32)
//   - Concurrencia segura (múltiples lectores / un escritor con std::shared_mutex)
//   - Búsqueda por prefijo sin asignaciones temporales (std::less<>)

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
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

namespace mini_kv {

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// 1. Constantes de formato binario y límites de seguridad
// ---------------------------------------------------------------------------
inline constexpr std::array<std::uint8_t, 4> kWalMagic = {'W', 'A', 'L', '1'};
inline constexpr std::array<std::uint8_t, 4> kSnapMagic = {'S', 'N', 'P', '1'};
inline constexpr std::uint32_t kFormatVersion = 1u;
inline constexpr std::uint32_t kSnapFooterMagic = 0x31444E45u; // "END1" en LE

inline constexpr std::size_t kWalHeaderSize = 16;
inline constexpr std::size_t kWalRecordHeaderSize = 24;
inline constexpr std::size_t kSnapHeaderSize = 24;
inline constexpr std::size_t kSnapFooterSize = 8;

inline constexpr std::uint32_t kMaxKeySize = 64u * 1024u;           // 64 KiB
inline constexpr std::uint32_t kMaxValueSize = 16u * 1024u * 1024u; // 16 MiB
inline constexpr std::uint32_t kMaxBatchOps = 4096u;

inline constexpr const char* kWalFileName = "data.wal";
inline constexpr const char* kWalTmpName = "wal.tmp";
inline constexpr const char* kSnapFileName = "snapshot.db";
inline constexpr const char* kSnapTmpName = "snapshot.tmp";

// ---------------------------------------------------------------------------
// 2. Tipos de estado y resultado explícitos (estilo C++20 sin std::expected)
// ---------------------------------------------------------------------------
enum class StatusCode : std::uint8_t {
    Ok = 0,
    NotFound,
    InvalidArgument,
    Corruption,
    IoError,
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
// 3. Codificación little-endian portátil (sin UB ni problemas de alineación)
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
    for (std::uint32_t i = 0; i < 8u; ++i) {
        dst[i] = static_cast<std::uint8_t>((v >> (i * 8u)) & 0xFFu);
    }
}

[[nodiscard]] inline std::uint64_t read_u64_le(const std::uint8_t* src) noexcept {
    std::uint64_t out = 0;
    for (std::uint32_t i = 0; i < 8u; ++i) {
        out |= static_cast<std::uint64_t>(src[i]) << (i * 8u);
    }
    return out;
}

inline void append_u8(std::vector<std::uint8_t>& out, std::uint8_t v) {
    out.push_back(v);
}

inline void append_u32_le(std::vector<std::uint8_t>& out, std::uint32_t v) {
    const std::size_t pos = out.size();
    out.resize(pos + 4);
    write_u32_le(out.data() + pos, v);
}

inline void append_bytes(
    std::vector<std::uint8_t>& out, const std::uint8_t* data, std::size_t len) {
    if (len == 0) {
        return;
    }
    const std::size_t pos = out.size();
    out.resize(pos + len);
    std::memcpy(out.data() + pos, data, len);
}

// ---------------------------------------------------------------------------
// 4. CRC32 IEEE 802.3 (polinomio reflejado 0xEDB88320, tabla constexpr)
// ---------------------------------------------------------------------------
constexpr std::array<std::uint32_t, 256> make_crc32_table() noexcept {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t i = 0; i < 256u; ++i) {
        std::uint32_t c = i;
        for (int bit = 0; bit < 8; ++bit) {
            c = (c & 1u) ? (0xEDB88320u ^ (c >> 1u)) : (c >> 1u);
        }
        table[i] = c;
    }
    return table;
}

inline constexpr auto kCrc32Table = make_crc32_table();

[[nodiscard]] inline std::uint32_t crc32_update(
    std::uint32_t crc, const std::uint8_t* data, std::size_t len) noexcept {
    for (std::size_t i = 0; i < len; ++i) {
        crc = kCrc32Table[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8u);
    }
    return crc;
}

[[nodiscard]] inline std::uint32_t crc32(
    const std::uint8_t* data, std::size_t len) noexcept {
    return crc32_update(0xFFFFFFFFu, data, len) ^ 0xFFFFFFFFu;
}

// ---------------------------------------------------------------------------
// 5. DurableFile: RAII multiplataforma sobre handles nativos con fsync real
// ---------------------------------------------------------------------------
class DurableFile {
public:
    DurableFile() noexcept = default;

    DurableFile(const DurableFile&) = delete;
    DurableFile& operator=(const DurableFile&) = delete;

    DurableFile(DurableFile&& other) noexcept : handle_(other.handle_) {
        other.handle_ = kInvalidHandle;
    }

    DurableFile& operator=(DurableFile&& other) noexcept {
        if (this != &other) {
            close();
            handle_ = other.handle_;
            other.handle_ = kInvalidHandle;
        }
        return *this;
    }

    ~DurableFile() noexcept { close(); }

    [[nodiscard]] bool is_open() const noexcept {
        return handle_ != kInvalidHandle;
    }

#if defined(_WIN32)
    static Result<DurableFile> open_rw_create(const fs::path& p) {
        return open_win32(p, GENERIC_READ | GENERIC_WRITE, OPEN_ALWAYS);
    }

    static Result<DurableFile> open_ro(const fs::path& p) {
        return open_win32(p, GENERIC_READ, OPEN_EXISTING);
    }

    static Result<DurableFile> open_trunc_rw(const fs::path& p) {
        return open_win32(p, GENERIC_READ | GENERIC_WRITE, CREATE_ALWAYS);
    }

    void close() noexcept {
        if (handle_ != kInvalidHandle) {
            ::CloseHandle(handle_);
            handle_ = kInvalidHandle;
        }
    }

    [[nodiscard]] Result<std::uint64_t> file_size() const {
        if (!is_open()) {
            return Result<std::uint64_t>::Error(StatusCode::IoError, "Archivo cerrado");
        }
        LARGE_INTEGER sz{};
        if (!::GetFileSizeEx(handle_, &sz) || sz.QuadPart < 0) {
            return Result<std::uint64_t>::Error(
                StatusCode::IoError, "GetFileSizeEx falló: " + last_os_error());
        }
        return Result<std::uint64_t>::Ok(static_cast<std::uint64_t>(sz.QuadPart));
    }

    Status seek(std::uint64_t offset) {
        if (!is_open()) {
            return Status::Error(StatusCode::IoError, "Archivo cerrado");
        }
        if (offset > static_cast<std::uint64_t>(std::numeric_limits<LONGLONG>::max())) {
            return Status::Error(StatusCode::InvalidArgument, "Offset fuera de rango");
        }
        LARGE_INTEGER pos{};
        pos.QuadPart = static_cast<LONGLONG>(offset);
        if (!::SetFilePointerEx(handle_, pos, nullptr, FILE_BEGIN)) {
            return Status::Error(
                StatusCode::IoError, "SetFilePointerEx falló: " + last_os_error());
        }
        return Status::Ok();
    }

    Result<std::size_t> read_exact(std::uint8_t* dst, std::size_t len) {
        if (!is_open()) {
            return Result<std::size_t>::Error(StatusCode::IoError, "Archivo cerrado");
        }
        std::size_t total = 0;
        while (total < len) {
            const DWORD chunk = static_cast<DWORD>(
                std::min<std::size_t>(len - total, 16u * 1024u * 1024u));
            DWORD got = 0;
            if (!::ReadFile(handle_, dst + total, chunk, &got, nullptr)) {
                return Result<std::size_t>::Error(
                    StatusCode::IoError, "ReadFile falló: " + last_os_error());
            }
            if (got == 0) {
                break; // EOF
            }
            total += static_cast<std::size_t>(got);
        }
        return Result<std::size_t>::Ok(total);
    }

    Status write_all(const std::uint8_t* src, std::size_t len) {
        if (!is_open()) {
            return Status::Error(StatusCode::IoError, "Archivo cerrado");
        }
        std::size_t total = 0;
        while (total < len) {
            const DWORD chunk = static_cast<DWORD>(
                std::min<std::size_t>(len - total, 16u * 1024u * 1024u));
            DWORD written = 0;
            if (!::WriteFile(handle_, src + total, chunk, &written, nullptr)) {
                return Status::Error(
                    StatusCode::IoError, "WriteFile falló: " + last_os_error());
            }
            if (written == 0) {
                return Status::Error(StatusCode::IoError, "WriteFile escribió 0 bytes");
            }
            total += static_cast<std::size_t>(written);
        }
        return Status::Ok();
    }

    Status truncate(std::uint64_t new_size) {
        Status st = seek(new_size);
        if (!st.ok()) {
            return st;
        }
        if (!::SetEndOfFile(handle_)) {
            return Status::Error(
                StatusCode::IoError, "SetEndOfFile falló: " + last_os_error());
        }
        return Status::Ok();
    }

    Status sync() {
        if (!is_open()) {
            return Status::Error(StatusCode::IoError, "Archivo cerrado");
        }
        if (!::FlushFileBuffers(handle_)) {
            return Status::Error(
                StatusCode::IoError, "FlushFileBuffers falló: " + last_os_error());
        }
        return Status::Ok();
    }

    static Status atomic_rename(const fs::path& src, const fs::path& dst) {
        if (!::MoveFileExW(
                src.c_str(), dst.c_str(),
                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            return Status::Error(
                StatusCode::IoError, "MoveFileExW falló: " + last_os_error());
        }
        return Status::Ok();
    }

    static Status sync_dir(const fs::path&) {
        // MOVEFILE_WRITE_THROUGH sincroniza la actualización en NTFS.
        return Status::Ok();
    }

private:
    using HandleType = HANDLE;
    static inline const HandleType kInvalidHandle = INVALID_HANDLE_VALUE;
    HandleType handle_{kInvalidHandle};

    explicit DurableFile(HandleType h) noexcept : handle_(h) {}

    static std::string last_os_error() {
        const DWORD err = ::GetLastError();
        return std::system_category().message(static_cast<int>(err));
    }

    static Result<DurableFile> open_win32(
        const fs::path& p, DWORD access, DWORD creation) {
        HANDLE h = ::CreateFileW(
            p.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, creation, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            return Result<DurableFile>::Error(
                StatusCode::IoError, "CreateFileW falló: " + last_os_error());
        }
        return Result<DurableFile>::Ok(DurableFile(h));
    }

#else
    static Result<DurableFile> open_rw_create(const fs::path& p) {
        return open_posix(p, O_RDWR | O_CREAT | kCloExecFlag, static_cast<mode_t>(0644));
    }

    static Result<DurableFile> open_ro(const fs::path& p) {
        return open_posix(p, O_RDONLY | kCloExecFlag, static_cast<mode_t>(0));
    }

    static Result<DurableFile> open_trunc_rw(const fs::path& p) {
        return open_posix(
            p, O_RDWR | O_CREAT | O_TRUNC | kCloExecFlag, static_cast<mode_t>(0644));
    }

    void close() noexcept {
        if (handle_ != kInvalidHandle) {
            ::close(handle_);
            handle_ = kInvalidHandle;
        }
    }

    [[nodiscard]] Result<std::uint64_t> file_size() const {
        if (!is_open()) {
            return Result<std::uint64_t>::Error(StatusCode::IoError, "Archivo cerrado");
        }
        struct stat st{};
        if (::fstat(handle_, &st) != 0 || st.st_size < 0) {
            return Result<std::uint64_t>::Error(
                StatusCode::IoError, "fstat falló: " + last_os_error(errno));
        }
        return Result<std::uint64_t>::Ok(static_cast<std::uint64_t>(st.st_size));
    }

    Status seek(std::uint64_t offset) {
        if (!is_open()) {
            return Status::Error(StatusCode::IoError, "Archivo cerrado");
        }
        if (offset > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max())) {
            return Status::Error(StatusCode::InvalidArgument, "Offset fuera de rango");
        }
        if (::lseek(handle_, static_cast<off_t>(offset), SEEK_SET) < 0) {
            return Status::Error(
                StatusCode::IoError, "lseek falló: " + last_os_error(errno));
        }
        return Status::Ok();
    }

    Result<std::size_t> read_exact(std::uint8_t* dst, std::size_t len) {
        if (!is_open()) {
            return Result<std::size_t>::Error(StatusCode::IoError, "Archivo cerrado");
        }
        std::size_t total = 0;
        while (total < len) {
            const ssize_t n = ::read(handle_, dst + total, len - total);
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return Result<std::size_t>::Error(
                    StatusCode::IoError, "read falló: " + last_os_error(errno));
            }
            if (n == 0) {
                break; // EOF
            }
            total += static_cast<std::size_t>(n);
        }
        return Result<std::size_t>::Ok(total);
    }

    Status write_all(const std::uint8_t* src, std::size_t len) {
        if (!is_open()) {
            return Status::Error(StatusCode::IoError, "Archivo cerrado");
        }
        std::size_t total = 0;
        while (total < len) {
            const ssize_t n = ::write(handle_, src + total, len - total);
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return Status::Error(
                    StatusCode::IoError, "write falló: " + last_os_error(errno));
            }
            if (n == 0) {
                return Status::Error(StatusCode::IoError, "write devolvió 0 bytes");
            }
            total += static_cast<std::size_t>(n);
        }
        return Status::Ok();
    }

    Status truncate(std::uint64_t new_size) {
        if (!is_open()) {
            return Status::Error(StatusCode::IoError, "Archivo cerrado");
        }
        if (new_size > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max())) {
            return Status::Error(StatusCode::InvalidArgument, "Tamaño fuera de rango");
        }
        while (::ftruncate(handle_, static_cast<off_t>(new_size)) != 0) {
            if (errno == EINTR) {
                continue;
            }
            return Status::Error(
                StatusCode::IoError, "ftruncate falló: " + last_os_error(errno));
        }
        return Status::Ok();
    }

    Status sync() {
        if (!is_open()) {
            return Status::Error(StatusCode::IoError, "Archivo cerrado");
        }
        while (::fsync(handle_) != 0) {
            if (errno == EINTR) {
                continue;
            }
            return Status::Error(
                StatusCode::IoError, "fsync falló: " + last_os_error(errno));
        }
        return Status::Ok();
    }

    static Status atomic_rename(const fs::path& src, const fs::path& dst) {
        if (::rename(src.c_str(), dst.c_str()) != 0) {
            return Status::Error(
                StatusCode::IoError, "rename falló: " + last_os_error(errno));
        }
        return Status::Ok();
    }

    static Status sync_dir(const fs::path& dir) {
        const int dfd = ::open(dir.c_str(), O_RDONLY | kDirFlag | kCloExecFlag);
        if (dfd < 0) {
            return Status::Error(
                StatusCode::IoError, "open(dir) falló: " + last_os_error(errno));
        }
        Status st = Status::Ok();
        while (::fsync(dfd) != 0) {
            if (errno == EINTR) {
                continue;
            }
            // Algunos filesystems virtuales (tmpfs/overlays) devuelven EINVAL/EROFS.
            if (errno == EINVAL || errno == EROFS) {
                break;
            }
            st = Status::Error(
                StatusCode::IoError, "fsync(dir) falló: " + last_os_error(errno));
            break;
        }
        ::close(dfd);
        return st;
    }

private:
    using HandleType = int;
    static constexpr HandleType kInvalidHandle = -1;
#if defined(O_CLOEXEC)
    static constexpr int kCloExecFlag = O_CLOEXEC;
#else
    static constexpr int kCloExecFlag = 0;
#endif
#if defined(O_DIRECTORY)
    static constexpr int kDirFlag = O_DIRECTORY;
#else
    static constexpr int kDirFlag = 0;
#endif

    HandleType handle_{kInvalidHandle};

    explicit DurableFile(HandleType h) noexcept : handle_(h) {}

    static std::string last_os_error(int err) {
        return std::generic_category().message(err);
    }

    static Result<DurableFile> open_posix(const fs::path& p, int flags, mode_t mode) {
        const int fd = ::open(p.c_str(), flags, mode);
        if (fd < 0) {
            return Result<DurableFile>::Error(
                StatusCode::IoError, "open falló: " + last_os_error(errno));
        }
        return Result<DurableFile>::Ok(DurableFile(fd));
    }
#endif
};

// ---------------------------------------------------------------------------
// 6. Operaciones públicas, lotes atómicos y políticas de recuperación
// ---------------------------------------------------------------------------
enum class RecordOp : std::uint8_t {
    Put = 1,
    Delete = 2,
    Batch = 3
};

enum class RecoveryPolicy : std::uint8_t {
    Strict = 0,       // Falla con Corruption ante cualquier daño o tail truncado
    TruncateTail = 1  // Trunca desde el primer registro dañado al final del WAL
};

struct Options {
    bool sync_on_write{true};
    RecoveryPolicy recovery_policy{RecoveryPolicy::TruncateTail};
};

struct RecoveryReport {
    std::uint64_t snapshot_seq{0};
    std::uint64_t replayed_records{0};
    std::uint64_t skipped_records{0};
    std::uint64_t truncated_bytes{0};
    bool corrupt_tail_detected{false};
};

struct StoreStats {
    std::size_t live_keys{0};
    std::uint64_t last_seq{0};
    std::uint64_t wal_bytes{0};
    std::uint64_t snapshot_bytes{0};
    RecoveryReport recovery{};
};

class WriteBatch {
public:
    struct Op {
        RecordOp type;
        std::string key;
        std::string value;
    };

    void put(std::string_view key, std::string_view value) {
        ops_.push_back(Op{RecordOp::Put, std::string(key), std::string(value)});
    }

    void del(std::string_view key) {
        ops_.push_back(Op{RecordOp::Delete, std::string(key), std::string{}});
    }

    [[nodiscard]] bool empty() const noexcept { return ops_.empty(); }
    [[nodiscard]] const std::vector<Op>& ops() const noexcept { return ops_; }

private:
    std::vector<Op> ops_{};
};

// ---------------------------------------------------------------------------
// 7. KvStore: motor WAL + Snapshot con garantías fuertes ante fallos
// ---------------------------------------------------------------------------
class KvStore {
public:
    KvStore(const KvStore&) = delete;
    KvStore& operator=(const KvStore&) = delete;
    KvStore(KvStore&&) = delete;
    KvStore& operator=(KvStore&&) = delete;

    static Result<std::unique_ptr<KvStore>> open(
        const fs::path& dir, Options opts = {}) {
        std::error_code ec;
        fs::create_directories(dir, ec);
        if (ec) {
            return Result<std::unique_ptr<KvStore>>::Error(
                StatusCode::IoError, "No se pudo crear directorio: " + ec.message());
        }

        // Limpiar temporales huérfanos dejados por un crash durante compactación.
        fs::remove(dir / kSnapTmpName, ec);
        ec.clear();
        fs::remove(dir / kWalTmpName, ec);

        std::unique_ptr<KvStore> store(new KvStore(dir, opts));
        Status st = store->recover();
        if (!st.ok()) {
            return Result<std::unique_ptr<KvStore>>::Error(st.code, std::move(st.message));
        }
        return Result<std::unique_ptr<KvStore>>::Ok(std::move(store));
    }

    Status put(std::string_view key, std::string_view value) {
        if (!valid_key(key) || value.size() > kMaxValueSize) {
            return Status::Error(
                StatusCode::InvalidArgument, "Clave o valor fuera de límites");
        }

        std::unique_lock<std::shared_mutex> lock(rw_mtx_);
        if (!healthy_) {
            return Status::Error(StatusCode::Unhealthy, "Store en estado no saludable");
        }

        const std::uint64_t next_seq = last_seq_ + 1u;
        const std::uint8_t* val_ptr = value.empty()
            ? nullptr
            : reinterpret_cast<const std::uint8_t*>(value.data());

        // REGLA DE ORO: primero persistir en WAL, luego mutar el mapa en memoria.
        Status st = append_wal_record(RecordOp::Put, key, val_ptr, value.size(), next_seq);
        if (!st.ok()) {
            return st;
        }

        set_in_map(key, value);
        last_seq_ = next_seq;
        return Status::Ok();
    }

    Status del(std::string_view key) {
        if (!valid_key(key)) {
            return Status::Error(StatusCode::InvalidArgument, "Clave inválida");
        }

        std::unique_lock<std::shared_mutex> lock(rw_mtx_);
        if (!healthy_) {
            return Status::Error(StatusCode::Unhealthy, "Store en estado no saludable");
        }

        if (map_.find(key) == map_.end()) {
            return Status::Ok(); // Eliminación idempotente sin crecer el WAL
        }

        const std::uint64_t next_seq = last_seq_ + 1u;
        Status st = append_wal_record(RecordOp::Delete, key, nullptr, 0, next_seq);
        if (!st.ok()) {
            return st;
        }

        erase_from_map(key);
        last_seq_ = next_seq;
        return Status::Ok();
    }

    Status commit(const WriteBatch& batch) {
        if (batch.empty()) {
            return Status::Ok();
        }
        if (batch.ops().size() > kMaxBatchOps) {
            return Status::Error(
                StatusCode::InvalidArgument, "Batch excede kMaxBatchOps");
        }

        Result<std::vector<std::uint8_t>> encoded = encode_batch_payload(batch);
        if (!encoded.ok()) {
            return encoded.status;
        }

        std::unique_lock<std::shared_mutex> lock(rw_mtx_);
        if (!healthy_) {
            return Status::Error(StatusCode::Unhealthy, "Store en estado no saludable");
        }

        const std::uint64_t next_seq = last_seq_ + 1u;
        Status st = append_wal_record(
            RecordOp::Batch, {}, encoded.value->data(), encoded.value->size(), next_seq);
        if (!st.ok()) {
            return st;
        }

        for (const auto& op : batch.ops()) {
            if (op.type == RecordOp::Put) {
                set_in_map(op.key, op.value);
            } else {
                erase_from_map(op.key);
            }
        }
        last_seq_ = next_seq;
        return Status::Ok();
    }

    [[nodiscard]] Result<std::string> get(std::string_view key) const {
        if (!valid_key(key)) {
            return Result<std::string>::Error(StatusCode::InvalidArgument, "Clave inválida");
        }

        std::shared_lock<std::shared_mutex> lock(rw_mtx_);
        const auto it = map_.find(key);
        if (it == map_.end()) {
            return Result<std::string>::Error(StatusCode::NotFound, "Clave no encontrada");
        }
        return Result<std::string>::Ok(it->second);
    }

    [[nodiscard]] std::vector<std::pair<std::string, std::string>> scan_prefix(
        std::string_view prefix, std::size_t limit = 0) const {
        std::shared_lock<std::shared_mutex> lock(rw_mtx_);
        std::vector<std::pair<std::string, std::string>> out;

        for (auto it = map_.lower_bound(prefix); it != map_.end(); ++it) {
            if (it->first.size() < prefix.size() ||
                std::string_view(it->first).substr(0, prefix.size()) != prefix) {
                break;
            }
            out.emplace_back(it->first, it->second);
            if (limit > 0 && out.size() >= limit) {
                break;
            }
        }
        return out;
    }

    Status sync() {
        std::unique_lock<std::shared_mutex> lock(rw_mtx_);
        if (!healthy_) {
            return Status::Error(StatusCode::Unhealthy, "Store en estado no saludable");
        }
        return wal_.sync();
    }

    // Compactación atómica: genera snapshot.db con el estado actual y reemplaza
    // data.wal por un WAL limpio con cabecera. Sobrevive crash en cualquier punto.
    Status compact() {
        std::unique_lock<std::shared_mutex> lock(rw_mtx_);
        if (!healthy_) {
            return Status::Error(StatusCode::Unhealthy, "Store en estado no saludable");
        }

        const fs::path snap_tmp = dir_ / kSnapTmpName;
        const fs::path snap_dst = dir_ / kSnapFileName;
        const fs::path wal_tmp = dir_ / kWalTmpName;
        const fs::path wal_dst = dir_ / kWalFileName;

        // 1. Escribir y sincronizar el nuevo snapshot en archivo temporal.
        Status st = write_snapshot(snap_tmp);
        if (!st.ok()) {
            std::error_code ec;
            fs::remove(snap_tmp, ec);
            return st;
        }

        // 2. Rename atómico sobre snapshot.db + fsync del directorio.
        st = DurableFile::atomic_rename(snap_tmp, snap_dst);
        if (!st.ok()) {
            return st;
        }
        st = DurableFile::sync_dir(dir_);
        if (!st.ok()) {
            return st;
        }

        // 3. Preparar un nuevo WAL vacío (solo cabecera de 16 bytes) en wal.tmp.
        st = write_empty_wal_file(wal_tmp);
        if (!st.ok()) {
            std::error_code ec;
            fs::remove(wal_tmp, ec);
            return st;
        }

        // 4. Cerrar WAL actual antes del rename (requisito estricto en Windows).
        wal_.close();
        st = DurableFile::atomic_rename(wal_tmp, wal_dst);
        if (!st.ok()) {
            // Intentar reabrir el WAL previo para no dejar el store inutilizable.
            auto reopen = DurableFile::open_rw_create(wal_dst);
            if (!reopen.ok()) {
                healthy_ = false;
                return reopen.status;
            }
            wal_ = std::move(*reopen.value);
            Status seek_st = wal_.seek(wal_size_);
            if (!seek_st.ok()) {
                healthy_ = false;
                return seek_st;
            }
            return st;
        }

        wal_size_ = kWalHeaderSize;
        Status dir_st = DurableFile::sync_dir(dir_);

        auto reopened = DurableFile::open_rw_create(wal_dst);
        if (!reopened.ok()) {
            healthy_ = false;
            return reopened.status;
        }
        wal_ = std::move(*reopened.value);
        Status seek_st = wal_.seek(wal_size_);
        if (!seek_st.ok()) {
            healthy_ = false;
            return seek_st;
        }
        return dir_st;
    }

    [[nodiscard]] StoreStats stats() const {
        std::shared_lock<std::shared_mutex> lock(rw_mtx_);
        std::error_code ec;
        std::uint64_t snap_bytes = 0;
        const fs::path snap_path = dir_ / kSnapFileName;
        if (fs::exists(snap_path, ec) && !ec) {
            const auto sz = fs::file_size(snap_path, ec);
            if (!ec) {
                snap_bytes = static_cast<std::uint64_t>(sz);
            }
        }
        return StoreStats{
            .live_keys = map_.size(),
            .last_seq = last_seq_,
            .wal_bytes = wal_size_,
            .snapshot_bytes = snap_bytes,
            .recovery = recovery_report_,
        };
    }

private:
    using MapType = std::map<std::string, std::string, std::less<>>;

    KvStore(fs::path dir, Options opts)
        : dir_(std::move(dir)), opts_(opts) {}

    [[nodiscard]] static bool valid_key(std::string_view key) noexcept {
        return !key.empty() && key.size() <= kMaxKeySize;
    }

    void set_in_map(std::string_view key, std::string_view value) {
        if (auto it = map_.find(key); it != map_.end()) {
            it->second = std::string(value);
        } else {
            map_.emplace(std::string(key), std::string(value));
        }
    }

    void erase_from_map(std::string_view key) {
        if (auto it = map_.find(key); it != map_.end()) {
            map_.erase(it);
        }
    }

    static std::array<std::uint8_t, kWalHeaderSize> make_wal_header() noexcept {
        std::array<std::uint8_t, kWalHeaderSize> hdr{};
        std::memcpy(hdr.data(), kWalMagic.data(), 4);
        write_u32_le(hdr.data() + 4, kFormatVersion);
        write_u32_le(hdr.data() + 8, 0u); // flags reservadas
        const std::uint32_t hcrc = crc32(hdr.data(), 12);
        write_u32_le(hdr.data() + 12, hcrc);
        return hdr;
    }

    static Status validate_wal_header(
        const std::array<std::uint8_t, kWalHeaderSize>& hdr) {
        if (std::memcmp(hdr.data(), kWalMagic.data(), 4) != 0) {
            return Status::Error(StatusCode::Corruption, "Magic inválido en WAL");
        }
        const std::uint32_t ver = read_u32_le(hdr.data() + 4);
        const std::uint32_t flags = read_u32_le(hdr.data() + 8);
        const std::uint32_t stored_crc = read_u32_le(hdr.data() + 12);
        const std::uint32_t calc_crc = crc32(hdr.data(), 12);
        if (ver != kFormatVersion || flags != 0u || stored_crc != calc_crc) {
            return Status::Error(StatusCode::Corruption, "Cabecera WAL corrupta o incompatible");
        }
        return Status::Ok();
    }

    static Status write_empty_wal_file(const fs::path& path) {
        auto file_res = DurableFile::open_trunc_rw(path);
        if (!file_res.ok()) {
            return file_res.status;
        }
        const auto hdr = make_wal_header();
        Status st = file_res.value->write_all(hdr.data(), hdr.size());
        if (!st.ok()) {
            return st;
        }
        return file_res.value->sync();
    }

    static Result<std::vector<std::uint8_t>> encode_batch_payload(
        const WriteBatch& batch) {
        std::vector<std::uint8_t> buf;
        append_u32_le(buf, static_cast<std::uint32_t>(batch.ops().size()));

        for (const auto& op : batch.ops()) {
            if (!valid_key(op.key) || op.value.size() > kMaxValueSize) {
                return Result<std::vector<std::uint8_t>>::Error(
                    StatusCode::InvalidArgument, "Operación inválida en WriteBatch");
            }
            if (op.type != RecordOp::Put && op.type != RecordOp::Delete) {
                return Result<std::vector<std::uint8_t>>::Error(
                    StatusCode::InvalidArgument, "Tipo de operación inválido en WriteBatch");
            }
            if (op.type == RecordOp::Delete && !op.value.empty()) {
                return Result<std::vector<std::uint8_t>>::Error(
                    StatusCode::InvalidArgument, "Delete en WriteBatch no debe llevar valor");
            }

            append_u8(buf, static_cast<std::uint8_t>(op.type));
            append_u32_le(buf, static_cast<std::uint32_t>(op.key.size()));
            append_u32_le(buf, static_cast<std::uint32_t>(op.value.size()));
            append_bytes(
                buf, reinterpret_cast<const std::uint8_t*>(op.key.data()), op.key.size());
            append_bytes(
                buf, reinterpret_cast<const std::uint8_t*>(op.value.data()), op.value.size());

            if (buf.size() > kMaxValueSize) {
                return Result<std::vector<std::uint8_t>>::Error(
                    StatusCode::InvalidArgument, "WriteBatch excede kMaxValueSize");
            }
        }
        return Result<std::vector<std::uint8_t>>::Ok(std::move(buf));
    }

    static Result<std::vector<WriteBatch::Op>> decode_batch_payload(
        const std::uint8_t* data, std::size_t len) {
        if (len < 4) {
            return Result<std::vector<WriteBatch::Op>>::Error(
                StatusCode::Corruption, "Payload de batch truncado");
        }
        const std::uint32_t count = read_u32_le(data);
        if (count == 0u || count > kMaxBatchOps) {
            return Result<std::vector<WriteBatch::Op>>::Error(
                StatusCode::Corruption, "Conteo inválido en WriteBatch");
        }

        std::vector<WriteBatch::Op> ops;
        ops.reserve(count);
        std::size_t offset = 4;

        for (std::uint32_t i = 0; i < count; ++i) {
            if (len - offset < 9) {
                return Result<std::vector<WriteBatch::Op>>::Error(
                    StatusCode::Corruption, "Sub-operación truncada en batch");
            }
            const std::uint8_t raw_op = data[offset];
            const std::uint32_t klen = read_u32_le(data + offset + 1);
            const std::uint32_t vlen = read_u32_le(data + offset + 5);
            offset += 9;

            if ((raw_op != static_cast<std::uint8_t>(RecordOp::Put) &&
                 raw_op != static_cast<std::uint8_t>(RecordOp::Delete)) ||
                klen == 0u || klen > kMaxKeySize || vlen > kMaxValueSize ||
                (raw_op == static_cast<std::uint8_t>(RecordOp::Delete) && vlen != 0u)) {
                return Result<std::vector<WriteBatch::Op>>::Error(
                    StatusCode::Corruption, "Metadatos inválidos en sub-operación de batch");
            }

            const std::uint64_t need =
                static_cast<std::uint64_t>(klen) + static_cast<std::uint64_t>(vlen);
            if (need > static_cast<std::uint64_t>(len - offset)) {
                return Result<std::vector<WriteBatch::Op>>::Error(
                    StatusCode::Corruption, "Datos truncados en sub-operación de batch");
            }

            WriteBatch::Op op{
                static_cast<RecordOp>(raw_op),
                std::string(reinterpret_cast<const char*>(data + offset), klen),
                vlen > 0u
                    ? std::string(reinterpret_cast<const char*>(data + offset + klen), vlen)
                    : std::string{}
            };
            offset += static_cast<std::size_t>(need);
            ops.push_back(std::move(op));
        }

        if (offset != len) {
            return Result<std::vector<WriteBatch::Op>>::Error(
                StatusCode::Corruption, "Bytes sobrantes inesperados en WriteBatch");
        }
        return Result<std::vector<WriteBatch::Op>>::Ok(std::move(ops));
    }

    Status append_wal_record(
        RecordOp op,
        std::string_view key,
        const std::uint8_t* val_ptr,
        std::size_t val_len,
        std::uint64_t seq) {
        const std::size_t total = kWalRecordHeaderSize + key.size() + val_len;
        std::vector<std::uint8_t> rec(total, 0);

        // Cabecera [4..23] (bytes [0..3] se llenan con el CRC al final).
        write_u64_le(rec.data() + 4, seq);
        rec[12] = static_cast<std::uint8_t>(op);
        // rec[13..15] permanecen en 0 (reservados).
        write_u32_le(rec.data() + 16, static_cast<std::uint32_t>(key.size()));
        write_u32_le(rec.data() + 20, static_cast<std::uint32_t>(val_len));

        if (!key.empty()) {
            std::memcpy(rec.data() + kWalRecordHeaderSize, key.data(), key.size());
        }
        if (val_len > 0 && val_ptr != nullptr) {
            std::memcpy(
                rec.data() + kWalRecordHeaderSize + key.size(), val_ptr, val_len);
        }

        const std::uint32_t record_crc = crc32(rec.data() + 4, rec.size() - 4);
        write_u32_le(rec.data(), record_crc);

        const std::uint64_t prev_size = wal_size_;
        Status st = wal_.write_all(rec.data(), rec.size());
        if (st.ok() && opts_.sync_on_write) {
            st = wal_.sync();
        }
        if (!st.ok()) {
            // Rollback explícito para evitar dejar un tail parcial tras error de E/S.
            Status tr = wal_.truncate(prev_size);
            if (!tr.ok()) {
                healthy_ = false;
            }
            return st;
        }

        wal_size_ += static_cast<std::uint64_t>(rec.size());
        return Status::Ok();
    }

    Status write_snapshot(const fs::path& tmp_path) const {
        auto file_res = DurableFile::open_trunc_rw(tmp_path);
        if (!file_res.ok()) {
            return file_res.status;
        }
        DurableFile& f = *file_res.value;

        std::array<std::uint8_t, kSnapHeaderSize> hdr{};
        std::memcpy(hdr.data(), kSnapMagic.data(), 4);
        write_u32_le(hdr.data() + 4, kFormatVersion);
        write_u64_le(hdr.data() + 8, last_seq_);
        write_u64_le(hdr.data() + 16, static_cast<std::uint64_t>(map_.size()));

        std::uint32_t running_crc = 0xFFFFFFFFu;
        running_crc = crc32_update(running_crc, hdr.data(), hdr.size());
        Status st = f.write_all(hdr.data(), hdr.size());
        if (!st.ok()) {
            return st;
        }

        std::array<std::uint8_t, 8> lens{};
        for (const auto& [k, v] : map_) {
            write_u32_le(lens.data(), static_cast<std::uint32_t>(k.size()));
            write_u32_le(lens.data() + 4, static_cast<std::uint32_t>(v.size()));
            running_crc = crc32_update(running_crc, lens.data(), lens.size());
            st = f.write_all(lens.data(), lens.size());
            if (!st.ok()) {
                return st;
            }

            const auto* kptr = reinterpret_cast<const std::uint8_t*>(k.data());
            running_crc = crc32_update(running_crc, kptr, k.size());
            st = f.write_all(kptr, k.size());
            if (!st.ok()) {
                return st;
            }

            if (!v.empty()) {
                const auto* vptr = reinterpret_cast<const std::uint8_t*>(v.data());
                running_crc = crc32_update(running_crc, vptr, v.size());
                st = f.write_all(vptr, v.size());
                if (!st.ok()) {
                    return st;
                }
            }
        }

        std::array<std::uint8_t, kSnapFooterSize> footer{};
        write_u32_le(footer.data(), running_crc ^ 0xFFFFFFFFu);
        write_u32_le(footer.data() + 4, kSnapFooterMagic);
        st = f.write_all(footer.data(), footer.size());
        if (!st.ok()) {
            return st;
        }
        return f.sync();
    }

    Status load_snapshot(const fs::path& snap_path) {
        std::error_code ec;
        if (!fs::exists(snap_path, ec) || ec) {
            return Status::Ok(); // No existe snapshot todavía
        }

        auto file_res = DurableFile::open_ro(snap_path);
        if (!file_res.ok()) {
            return file_res.status;
        }
        DurableFile& f = *file_res.value;

        auto sz_res = f.file_size();
        if (!sz_res.ok()) {
            return sz_res.status;
        }
        const std::uint64_t total_size = *sz_res.value;
        if (total_size < kSnapHeaderSize + kSnapFooterSize) {
            return Status::Error(StatusCode::Corruption, "Snapshot demasiado pequeño");
        }

        std::array<std::uint8_t, kSnapHeaderSize> hdr{};
        auto r = f.read_exact(hdr.data(), hdr.size());
        if (!r.ok() || *r.value != hdr.size()) {
            return Status::Error(StatusCode::Corruption, "No se pudo leer cabecera snapshot");
        }

        if (std::memcmp(hdr.data(), kSnapMagic.data(), 4) != 0 ||
            read_u32_le(hdr.data() + 4) != kFormatVersion) {
            return Status::Error(StatusCode::Corruption, "Magic o versión snapshot inválidos");
        }

        const std::uint64_t snap_seq = read_u64_le(hdr.data() + 8);
        const std::uint64_t entry_count = read_u64_le(hdr.data() + 16);

        std::uint32_t running_crc = 0xFFFFFFFFu;
        running_crc = crc32_update(running_crc, hdr.data(), hdr.size());

        std::uint64_t remaining = total_size - kSnapHeaderSize - kSnapFooterSize;
        MapType loaded;
        std::string prev_key;
        bool has_prev = false;

        std::array<std::uint8_t, 8> lens{};
        for (std::uint64_t i = 0; i < entry_count; ++i) {
            if (remaining < 8) {
                return Status::Error(StatusCode::Corruption, "Snapshot truncado en longitudes");
            }
            r = f.read_exact(lens.data(), lens.size());
            if (!r.ok() || *r.value != lens.size()) {
                return Status::Error(StatusCode::Corruption, "Lectura fallida en snapshot");
            }
            running_crc = crc32_update(running_crc, lens.data(), lens.size());
            remaining -= 8;

            const std::uint32_t klen = read_u32_le(lens.data());
            const std::uint32_t vlen = read_u32_le(lens.data() + 4);
            const std::uint64_t pair_bytes =
                static_cast<std::uint64_t>(klen) + static_cast<std::uint64_t>(vlen);
            if (klen == 0u || klen > kMaxKeySize || vlen > kMaxValueSize ||
                pair_bytes > remaining) {
                return Status::Error(StatusCode::Corruption, "Entrada corrupta en snapshot");
            }

            std::string key(klen, '\0');
            auto* kptr = reinterpret_cast<std::uint8_t*>(key.data());
            r = f.read_exact(kptr, key.size());
            if (!r.ok() || *r.value != key.size()) {
                return Status::Error(StatusCode::Corruption, "Lectura de clave fallida");
            }
            running_crc = crc32_update(running_crc, kptr, key.size());

            std::string val(vlen, '\0');
            if (vlen > 0u) {
                auto* vptr = reinterpret_cast<std::uint8_t*>(val.data());
                r = f.read_exact(vptr, val.size());
                if (!r.ok() || *r.value != val.size()) {
                    return Status::Error(StatusCode::Corruption, "Lectura de valor fallida");
                }
                running_crc = crc32_update(running_crc, vptr, val.size());
            }

            // El snapshot siempre se escribe ordenado y sin claves duplicadas.
            if (has_prev && key <= prev_key) {
                return Status::Error(
                    StatusCode::Corruption, "Claves desordenadas o duplicadas en snapshot");
            }
            prev_key = key;
            has_prev = true;
            loaded.emplace(std::move(key), std::move(val));
            remaining -= pair_bytes;
        }

        if (remaining != 0) {
            return Status::Error(StatusCode::Corruption, "Bytes sobrantes en snapshot");
        }

        std::array<std::uint8_t, kSnapFooterSize> footer{};
        r = f.read_exact(footer.data(), footer.size());
        if (!r.ok() || *r.value != footer.size()) {
            return Status::Error(StatusCode::Corruption, "No se pudo leer footer snapshot");
        }

        const std::uint32_t stored_crc = read_u32_le(footer.data());
        const std::uint32_t magic = read_u32_le(footer.data() + 4);
        if (magic != kSnapFooterMagic || stored_crc != (running_crc ^ 0xFFFFFFFFu)) {
            return Status::Error(StatusCode::Corruption, "CRC o magic de footer inválidos");
        }

        map_ = std::move(loaded);
        last_seq_ = snap_seq;
        recovery_report_.snapshot_seq = snap_seq;
        return Status::Ok();
    }

    Status recover() {
        Status st = load_snapshot(dir_ / kSnapFileName);
        if (!st.ok()) {
            return st;
        }

        const fs::path wal_path = dir_ / kWalFileName;
        auto wal_res = DurableFile::open_rw_create(wal_path);
        if (!wal_res.ok()) {
            return wal_res.status;
        }
        wal_ = std::move(*wal_res.value);

        auto sz_res = wal_.file_size();
        if (!sz_res.ok()) {
            return sz_res.status;
        }
        const std::uint64_t fsize = *sz_res.value;

        if (fsize == 0) {
            const auto hdr = make_wal_header();
            st = wal_.write_all(hdr.data(), hdr.size());
            if (!st.ok()) {
                return st;
            }
            st = wal_.sync();
            if (!st.ok()) {
                return st;
            }
            st = DurableFile::sync_dir(dir_);
            if (!st.ok()) {
                return st;
            }
            wal_size_ = kWalHeaderSize;
            return Status::Ok();
        }

        if (fsize < kWalHeaderSize) {
            if (opts_.recovery_policy == RecoveryPolicy::Strict) {
                return Status::Error(StatusCode::Corruption, "Cabecera WAL truncada");
            }
            st = wal_.truncate(0);
            if (!st.ok()) {
                return st;
            }
            const auto hdr = make_wal_header();
            st = wal_.write_all(hdr.data(), hdr.size());
            if (!st.ok()) {
                return st;
            }
            st = wal_.sync();
            if (!st.ok()) {
                return st;
            }
            wal_size_ = kWalHeaderSize;
            recovery_report_.truncated_bytes = fsize;
            recovery_report_.corrupt_tail_detected = true;
            return Status::Ok();
        }

        std::array<std::uint8_t, kWalHeaderSize> whdr{};
        auto r = wal_.read_exact(whdr.data(), whdr.size());
        if (!r.ok() || *r.value != whdr.size()) {
            return Status::Error(StatusCode::IoError, "Error leyendo cabecera WAL");
        }
        st = validate_wal_header(whdr);
        if (!st.ok()) {
            return st;
        }

        std::uint64_t valid_offset = kWalHeaderSize;
        std::string corrupt_reason;
        std::vector<std::uint8_t> payload;
        std::array<std::uint8_t, kWalRecordHeaderSize> rhdr{};

        while (valid_offset < fsize) {
            const std::uint64_t remaining = fsize - valid_offset;
            if (remaining < kWalRecordHeaderSize) {
                corrupt_reason = "Cabecera de registro WAL truncada";
                break;
            }

            r = wal_.read_exact(rhdr.data(), rhdr.size());
            if (!r.ok() || *r.value != rhdr.size()) {
                return Status::Error(StatusCode::IoError, "Error leyendo registro WAL");
            }

            const std::uint32_t stored_crc = read_u32_le(rhdr.data());
            const std::uint64_t seq = read_u64_le(rhdr.data() + 4);
            const std::uint8_t raw_op = rhdr[12];
            const bool reserved_zero = (rhdr[13] == 0u && rhdr[14] == 0u && rhdr[15] == 0u);
            const std::uint32_t klen = read_u32_le(rhdr.data() + 16);
            const std::uint32_t vlen = read_u32_le(rhdr.data() + 20);

            if (!reserved_zero ||
                (raw_op != static_cast<std::uint8_t>(RecordOp::Put) &&
                 raw_op != static_cast<std::uint8_t>(RecordOp::Delete) &&
                 raw_op != static_cast<std::uint8_t>(RecordOp::Batch))) {
                corrupt_reason = "Tipo de operación o flags reservados inválidos";
                break;
            }

            const auto op = static_cast<RecordOp>(raw_op);
            if ((op == RecordOp::Put && (klen == 0u || klen > kMaxKeySize || vlen > kMaxValueSize)) ||
                (op == RecordOp::Delete && (klen == 0u || klen > kMaxKeySize || vlen != 0u)) ||
                (op == RecordOp::Batch && (klen != 0u || vlen == 0u || vlen > kMaxValueSize))) {
                corrupt_reason = "Longitudes inválidas en registro WAL";
                break;
            }

            const std::uint64_t payload_bytes =
                static_cast<std::uint64_t>(klen) + static_cast<std::uint64_t>(vlen);
            if (payload_bytes > remaining - kWalRecordHeaderSize) {
                corrupt_reason = "Payload de registro WAL truncado";
                break;
            }

            payload.resize(static_cast<std::size_t>(payload_bytes));
            if (payload_bytes > 0) {
                r = wal_.read_exact(payload.data(), payload.size());
                if (!r.ok() || *r.value != payload.size()) {
                    return Status::Error(StatusCode::IoError, "Error leyendo payload WAL");
                }
            }

            std::uint32_t crc = 0xFFFFFFFFu;
            crc = crc32_update(crc, rhdr.data() + 4, kWalRecordHeaderSize - 4);
            if (!payload.empty()) {
                crc = crc32_update(crc, payload.data(), payload.size());
            }
            crc ^= 0xFFFFFFFFu;

            if (crc != stored_crc) {
                corrupt_reason = "Checksum CRC32 inválido en registro WAL";
                break;
            }

            // Si es batch, validar estructura completa antes de tocar el mapa.
            std::vector<WriteBatch::Op> batch_ops;
            if (op == RecordOp::Batch) {
                auto decoded = decode_batch_payload(payload.data(), payload.size());
                if (!decoded.ok()) {
                    corrupt_reason = decoded.status.message;
                    break;
                }
                batch_ops = std::move(*decoded.value);
            }

            // Replay idempotente: ignora registros ya incluidos en snapshot.db.
            if (seq <= last_seq_) {
                ++recovery_report_.skipped_records;
            } else {
                if (op == RecordOp::Put) {
                    std::string_view key_sv(
                        reinterpret_cast<const char*>(payload.data()), klen);
                    std::string_view val_sv(
                        vlen > 0u ? reinterpret_cast<const char*>(payload.data() + klen) : "",
                        vlen);
                    set_in_map(key_sv, val_sv);
                } else if (op == RecordOp::Delete) {
                    std::string_view key_sv(
                        reinterpret_cast<const char*>(payload.data()), klen);
                    erase_from_map(key_sv);
                } else {
                    for (const auto& bop : batch_ops) {
                        if (bop.type == RecordOp::Put) {
                            set_in_map(bop.key, bop.value);
                        } else {
                            erase_from_map(bop.key);
                        }
                    }
                }
                last_seq_ = seq;
                ++recovery_report_.replayed_records;
            }

            valid_offset += kWalRecordHeaderSize + payload_bytes;
        }

        if (valid_offset < fsize) {
            if (opts_.recovery_policy == RecoveryPolicy::Strict) {
                return Status::Error(StatusCode::Corruption, std::move(corrupt_reason));
            }
            st = wal_.truncate(valid_offset);
            if (!st.ok()) {
                return st;
            }
            st = wal_.sync();
            if (!st.ok()) {
                return st;
            }
            recovery_report_.truncated_bytes = fsize - valid_offset;
            recovery_report_.corrupt_tail_detected = true;
        }

        wal_size_ = valid_offset;
        return wal_.seek(wal_size_);
    }

    fs::path dir_;
    Options opts_;
    mutable std::shared_mutex rw_mtx_;
    DurableFile wal_;
    MapType map_;
    std::uint64_t last_seq_{0};
    std::uint64_t wal_size_{0};
    bool healthy_{true};
    RecoveryReport recovery_report_{};
};

} // namespace mini_kv

// ---------------------------------------------------------------------------
// 8. Suite de pruebas autocontenida (incluye simulación real de crashes)
// ---------------------------------------------------------------------------
namespace {

void require(bool condition, const char* msg) {
    if (!condition) {
        throw std::runtime_error(msg);
    }
}

struct TempDirGuard {
    std::filesystem::path path;

    explicit TempDirGuard(const char* prefix) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() /
               (std::string(prefix) + "_" + std::to_string(stamp));
        std::filesystem::remove_all(path);
    }

    ~TempDirGuard() noexcept {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

void append_raw_bytes(const std::filesystem::path& p, const std::vector<std::uint8_t>& bytes) {
    auto f = mini_kv::DurableFile::open_rw_create(p);
    require(f.ok(), "No se pudo abrir archivo para inyección de fallo");
    auto sz = f.value->file_size();
    require(sz.ok() && f.value->seek(*sz.value).ok(), "No se pudo posicionar al final");
    require(f.value->write_all(bytes.data(), bytes.size()).ok(), "Error inyectando bytes");
    require(f.value->sync().ok(), "Error sincronizando bytes inyectados");
}

std::vector<std::uint8_t> build_raw_put_record(
    std::uint64_t seq, std::string_view key, std::string_view val) {
    std::vector<std::uint8_t> rec(mini_kv::kWalRecordHeaderSize + key.size() + val.size(), 0);
    mini_kv::write_u64_le(rec.data() + 4, seq);
    rec[12] = static_cast<std::uint8_t>(mini_kv::RecordOp::Put);
    mini_kv::write_u32_le(rec.data() + 16, static_cast<std::uint32_t>(key.size()));
    mini_kv::write_u32_le(rec.data() + 20, static_cast<std::uint32_t>(val.size()));
    std::memcpy(rec.data() + mini_kv::kWalRecordHeaderSize, key.data(), key.size());
    std::memcpy(rec.data() + mini_kv::kWalRecordHeaderSize + key.size(), val.data(), val.size());
    const std::uint32_t c = mini_kv::crc32(rec.data() + 4, rec.size() - 4);
    mini_kv::write_u32_le(rec.data(), c);
    return rec;
}

} // namespace

int main() {
    using namespace mini_kv;

    // [1] Verificación IEEE CRC32 ("123456789" -> 0xCBF43926)
    {
        constexpr std::string_view sample = "123456789";
        const auto* ptr = reinterpret_cast<const std::uint8_t*>(sample.data());
        const std::uint32_t full = crc32(ptr, sample.size());
        const std::uint32_t inc =
            crc32_update(crc32_update(0xFFFFFFFFu, ptr, 4), ptr + 4, 5) ^ 0xFFFFFFFFu;
        require(full == 0xCBF43926u, "CRC32 IEEE no coincide con el vector estándar");
        require(inc == full, "CRC32 incremental no coincide con el completo");
        std::cout << "[1] CRC32 IEEE + incremental: OK\n";
    }

    TempDirGuard tmp("mini_wal_kv_test");
    const std::filesystem::path wal_path = tmp.path / kWalFileName;

    // [2] CRUD + Tombstones + Prefijos + Persistencia
    {
        auto res = KvStore::open(tmp.path);
        require(res.ok(), "open inicial falló");
        auto& db = **res.value;

        require(db.put("user:1", "ana").ok(), "put user:1 falló");
        require(db.put("user:2", "luis").ok(), "put user:2 falló");
        require(db.put("user:1", "ana_v2").ok(), "overwrite user:1 falló");
        require(db.put("cfg:mode", "prod").ok(), "put cfg:mode falló");
        require(db.del("user:2").ok(), "del user:2 falló");

        auto scan = db.scan_prefix("user:");
        require(scan.size() == 1 && scan[0].first == "user:1" && scan[0].second == "ana_v2",
                "scan_prefix devolvió resultado incorrecto");
    }

    {
        auto res = KvStore::open(tmp.path);
        require(res.ok(), "reopen [2] falló");
        auto& db = **res.value;

        auto v1 = db.get("user:1");
        auto v2 = db.get("user:2");
        require(v1.ok() && *v1.value == "ana_v2", "overwrite no persistió");
        require(v2.status.code == StatusCode::NotFound, "delete no persistió");
        std::cout << "[2] CRUD, tombstone, scan_prefix y persistencia: OK\n";
    }

    // [3] WriteBatch atómico (transferencia entre dos cuentas)
    std::uint64_t seq_after_batch = 0;
    {
        auto res = KvStore::open(tmp.path);
        require(res.ok(), "reopen [3] falló");
        auto& db = **res.value;

        require(db.put("acct:ana", "1000").ok(), "put acct:ana falló");
        require(db.put("acct:luis", "500").ok(), "put acct:luis falló");

        WriteBatch transfer;
        transfer.put("acct:ana", "750");
        transfer.put("acct:luis", "750");
        require(db.commit(transfer).ok(), "commit WriteBatch falló");
        seq_after_batch = db.stats().last_seq;
    }

    // [4] Crash Recovery: escritura truncada a mitad de un registro
    {
        auto partial = build_raw_put_record(seq_after_batch + 1u, "ghost", "torn_payload");
        partial.resize(19); // Cortar antes de terminar la cabecera/payload
        append_raw_bytes(wal_path, partial);

        Options strict_opts;
        strict_opts.recovery_policy = RecoveryPolicy::Strict;
        auto strict_res = KvStore::open(tmp.path, strict_opts);
        require(!strict_res.ok() && strict_res.status.code == StatusCode::Corruption,
                "Modo Strict debió detectar tail truncado");

        Options trunc_opts;
        trunc_opts.recovery_policy = RecoveryPolicy::TruncateTail;
        auto recover_res = KvStore::open(tmp.path, trunc_opts);
        require(recover_res.ok(), "TruncateTail debió recuperarse");
        const auto st = recover_res.value->get()->stats();
        require(st.recovery.corrupt_tail_detected && st.recovery.truncated_bytes == 19,
                "Reporte de truncado incorrecto");
        require(*recover_res.value->get()->get("acct:ana").value == "750",
                "Estado previo de batch se perdió tras recuperación");
        require(recover_res.value->get()->put("post:crash", "ok").ok(),
                "Escritura posterior a truncado falló");
        std::cout << "[3-4] WriteBatch atómico y recuperación de tail truncado: OK\n";
    }

    // [5] Detección de bit-flip en payload con longitud aparentemente válida
    {
        std::uint64_t next_seq = 0;
        {
            auto res = KvStore::open(tmp.path);
            require(res.ok(), "reopen [5] falló");
            next_seq = res.value->get()->stats().last_seq + 1u;
        }

        auto bad_rec = build_raw_put_record(next_seq, "corrupt_k", "good_val");
        bad_rec.back() ^= 0x01u; // Flip de 1 solo bit en el último byte
        append_raw_bytes(wal_path, bad_rec);

        Options strict_opts;
        strict_opts.recovery_policy = RecoveryPolicy::Strict;
        auto strict_res = KvStore::open(tmp.path, strict_opts);
        require(!strict_res.ok() && strict_res.status.code == StatusCode::Corruption,
                "Strict debió rechazar bit-flip");

        auto trunc_res = KvStore::open(tmp.path);
        require(trunc_res.ok(), "TruncateTail debió descartar registro con CRC inválido");
        const auto st = trunc_res.value->get()->stats();
        require(st.recovery.truncated_bytes == bad_rec.size(),
                "No se truncó el registro corrupto completo");
        require(trunc_res.value->get()->get("corrupt_k").status.code == StatusCode::NotFound,
                "La clave corrupta no debió aplicarse");
        std::cout << "[5] Detección de bit-flip CRC32 y descarte limpio: OK\n";
    }

    // [6] Compactación atómica + limpieza de .tmp huérfanos + replay post-snapshot
    {
        // Inyectar archivos .tmp falsos como si un crash hubiera ocurrido a mitad
        append_raw_bytes(tmp.path / kSnapTmpName, {1, 2, 3, 4});
        append_raw_bytes(tmp.path / kWalTmpName, {5, 6, 7, 8});

        auto res = KvStore::open(tmp.path);
        require(res.ok(), "open [6] falló");
        require(!std::filesystem::exists(tmp.path / kSnapTmpName), "snapshot.tmp no fue limpiado");
        require(!std::filesystem::exists(tmp.path / kWalTmpName), "wal.tmp no fue limpiado");

        auto& db = **res.value;
        for (int i = 0; i < 50; ++i) {
            require(db.put("item:" + std::to_string(i), "v" + std::to_string(i)).ok(),
                    "put item falló");
        }
        for (int i = 0; i < 20; ++i) {
            require(db.del("item:" + std::to_string(i)).ok(), "del item falló");
        }

        require(db.compact().ok(), "compact() falló");
        const auto after_compact = db.stats();
        require(after_compact.wal_bytes == kWalHeaderSize,
                "El WAL no quedó reiniciado tras compactación");
        require(after_compact.snapshot_bytes > kSnapHeaderSize + kSnapFooterSize,
                "snapshot.db quedó vacío");
        require(db.put("after:snap", "vivo").ok(), "put tras compact() falló");
    }

    {
        auto res = KvStore::open(tmp.path);
        require(res.ok(), "reopen tras compact() falló");
        auto& db = **res.value;
        require(db.get("item:0").status.code == StatusCode::NotFound, "Tombstone revivió");
        require(*db.get("item:49").value == "v49", "Falta dato de snapshot");
        require(*db.get("after:snap").value == "vivo", "Falta dato posterior a snapshot");
        require(*db.get("post:crash").value == "ok", "Falta dato histórico");
        std::cout << "[6] Compactación atómica, limpieza .tmp y snapshot replay: OK\n";
    }

    // [7] Prueba concurrente (1 escritor + 2 lectores bajo TSan)
    {
        TempDirGuard conc_tmp("mini_wal_kv_conc");
        Options opts;
        opts.sync_on_write = false; // Throughput alto; fsync explícito al final
        auto res = KvStore::open(conc_tmp.path, opts);
        require(res.ok(), "open [7] falló");
        auto& db = **res.value;

        std::atomic<bool> done{false};
        std::atomic<bool> failed{false};

        std::thread writer([&] {
            for (int i = 0; i < 200; ++i) {
                if (!db.put("k:" + std::to_string(i), std::to_string(i)).ok()) {
                    failed.store(true);
                    break;
                }
            }
            if (!db.sync().ok()) {
                failed.store(true);
            }
            done.store(true);
        });

        auto reader_fn = [&] {
            while (!done.load()) {
                auto v = db.get("k:10");
                if (!v.ok() && v.status.code != StatusCode::NotFound) {
                    failed.store(true);
                    break;
                }
                if (v.ok() && *v.value != "10") {
                    failed.store(true);
                    break;
                }
            }
        };

        std::thread r1(reader_fn);
        std::thread r2(reader_fn);
        writer.join();
        r1.join();
        r2.join();

        require(!failed.load(), "Error en acceso concurrente");
        require(*db.get("k:199").value == "199", "Última clave concurrente faltante");
        std::cout << "[7] Concurrencia lector/escritor: OK\n";
    }

    return 0;
}
// custom_allocator.cpp
// Gestor de memoria propia en C++20 (cero dependencias externas):
//   - ArenaAllocator: bump allocator alineado, overflow-safe, RAII Scope,
//     destructores LIFO, canaries front/back y poisoning de debug.
//   - SlabPool: pool O(1) de bloques fijos con free-list intrusiva por índices,
//     estado por slot (Free/InUse/Quarantined), detección de double-free y
//     corrupción de lista libre.
//   - ArenaStlAllocator<T>: adaptador STL para std::vector y std::basic_string.

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace custom_mem {

// ---------------------------------------------------------------------------
// 1. Utilidades numéricas seguras (sin UB ni wrap-around) y constantes
// ---------------------------------------------------------------------------
inline constexpr std::uint64_t kFrontCanary = 0xC0DEC0DEBEEFCAFEull;
inline constexpr std::uint64_t kBackCanary  = 0xBAADF00D5A5A5A5Aull;
inline constexpr std::uint64_t kSlotLiveMagic = 0x4C495645534C4F54ull; // "LIVESLOT"
inline constexpr std::uint64_t kSlotFreeMagic = 0x46524545534C4F54ull; // "FREESLOT"
inline constexpr std::uint64_t kNoHeader = std::numeric_limits<std::uint64_t>::max();
inline constexpr std::size_t kNoSlot = std::numeric_limits<std::size_t>::max();

// Patrones de envenenamiento para evidenciar memoria sin inicializar o liberada.
inline constexpr int kAllocPoison = 0xCD;
inline constexpr int kFreePoison  = 0xDD;

[[nodiscard]] constexpr bool is_power_of_two(std::size_t x) noexcept {
    return x > 0u && (x & (x - 1u)) == 0u;
}

[[nodiscard]] constexpr std::size_t align_padding(
    std::uintptr_t addr, std::size_t alignment) noexcept {
    const std::size_t rem =
        static_cast<std::size_t>(addr & (static_cast<std::uintptr_t>(alignment) - 1u));
    return (rem == 0u) ? 0u : (alignment - rem);
}

[[nodiscard]] constexpr bool checked_add(
    std::size_t a, std::size_t b, std::size_t& out) noexcept {
    if (b > std::numeric_limits<std::size_t>::max() - a) {
        return false;
    }
    out = a + b;
    return true;
}

[[nodiscard]] constexpr bool checked_mul(
    std::size_t a, std::size_t b, std::size_t& out) noexcept {
    if (a != 0u && b > std::numeric_limits<std::size_t>::max() / a) {
        return false;
    }
    out = a * b;
    return true;
}

[[nodiscard]] constexpr bool checked_align_up(
    std::size_t value, std::size_t alignment, std::size_t& out) noexcept {
    if (!is_power_of_two(alignment)) {
        return false;
    }
    const std::size_t mask = alignment - 1u;
    if (value > std::numeric_limits<std::size_t>::max() - mask) {
        return false;
    }
    out = (value + mask) & ~mask;
    return true;
}

struct IntegrityReport {
    bool ok{true};
    std::size_t checked_blocks{0};
    const char* message{"OK"};
};

// ---------------------------------------------------------------------------
// 2. ArenaAllocator: reserva lineal O(1) con Scope RAII, LIFO y canaries
// ---------------------------------------------------------------------------
class ArenaAllocator {
private:
    struct DebugHeader {
        std::uint64_t front_canary;
        std::uint64_t user_size;
        std::uint64_t alignment;
        std::uint64_t prev_header; // Offset respecto a base_, o kNoHeader
    };
    static_assert(sizeof(DebugHeader) == 32u);
    static_assert(alignof(DebugHeader) == 8u);

    struct DtorNode {
        void (*destroy)(void*) noexcept;
        void* object;
        DtorNode* prev;
    };

public:
    struct Marker {
    private:
        std::size_t offset{0};
        std::size_t allocation_count{0};
        std::uint64_t last_header_offset{kNoHeader};
        std::uint64_t generation{0};
        DtorNode* dtor_head{nullptr};

        friend class ArenaAllocator;
    };

    class Scope {
    public:
        explicit Scope(ArenaAllocator& arena) noexcept
            : arena_(arena), marker_(arena.mark()) {}

        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;
        Scope(Scope&&) = delete;
        Scope& operator=(Scope&&) = delete;

        ~Scope() noexcept {
            (void)arena_.rewind(marker_);
        }

    private:
        ArenaAllocator& arena_;
        Marker marker_;
    };

    struct Stats {
        std::size_t capacity_bytes{0};
        std::size_t used_bytes{0};
        std::size_t peak_bytes{0};
        std::size_t remaining_bytes{0};
        std::size_t allocation_count{0};
        bool guards_enabled{false};
    };

    explicit ArenaAllocator(
        std::size_t capacity_bytes,
        std::size_t base_alignment = 64u,
        bool enable_guards = true)
        : capacity_(capacity_bytes),
          base_alignment_(base_alignment),
          enable_guards_(enable_guards) {
        if (capacity_bytes == 0u) {
            throw std::invalid_argument("capacity_bytes debe ser mayor que 0.");
        }
        if (!is_power_of_two(base_alignment)) {
            throw std::invalid_argument("base_alignment debe ser potencia de 2.");
        }

        // operator new con std::align_val_t (C++17/20) no exige que capacity_bytes
        // sea múltiplo de base_alignment, evitando incompatibilidades con MSVC.
        base_ = static_cast<std::byte*>(
            ::operator new(capacity_, std::align_val_t(base_alignment_)));

        if (enable_guards_) {
            std::memset(base_, kFreePoison, capacity_);
        }
    }

    // No copiable ni movible: Scope y ArenaStlAllocator referencian esta dirección.
    ArenaAllocator(const ArenaAllocator&) = delete;
    ArenaAllocator& operator=(const ArenaAllocator&) = delete;
    ArenaAllocator(ArenaAllocator&&) = delete;
    ArenaAllocator& operator=(ArenaAllocator&&) = delete;

    ~ArenaAllocator() noexcept {
        run_destructors_until(nullptr);
        if (base_ != nullptr) {
            ::operator delete(base_, std::align_val_t(base_alignment_));
            base_ = nullptr;
        }
    }

    // Reserva cruda alineada. Devuelve nullptr si hay OOM, overflow o alineación inválida.
    [[nodiscard]] void* allocate_raw(
        std::size_t size, std::size_t alignment = alignof(std::max_align_t)) noexcept {
        if (!is_power_of_two(alignment)) {
            return nullptr;
        }

        const std::size_t header_bytes = enable_guards_ ? sizeof(DebugHeader) : 0u;
        const std::size_t footer_bytes = enable_guards_ ? sizeof(std::uint64_t) : 0u;
        const std::size_t eff_align = enable_guards_
            ? std::max<std::size_t>(alignment, alignof(DebugHeader))
            : alignment;

        // Cómputo estricto mediante resta para impedir integer overflow en sumas.
        if (offset_ > capacity_ || (capacity_ - offset_) < header_bytes) {
            return nullptr;
        }

        const std::size_t after_hdr = offset_ + header_bytes;
        const std::uintptr_t base_addr = reinterpret_cast<std::uintptr_t>(base_);
        const std::uintptr_t cur_addr = base_addr + static_cast<std::uintptr_t>(after_hdr);
        const std::size_t pad = align_padding(cur_addr, eff_align);

        if ((capacity_ - after_hdr) < pad) {
            return nullptr;
        }

        const std::size_t user_offset = after_hdr + pad;
        if (size > (capacity_ - user_offset)) {
            return nullptr;
        }

        const std::size_t after_user = user_offset + size;
        if ((capacity_ - after_user) < footer_bytes) {
            return nullptr;
        }

        const std::size_t new_offset = after_user + footer_bytes;

        if (enable_guards_) {
            const std::size_t hdr_offset = user_offset - sizeof(DebugHeader);
            const DebugHeader hdr{
                .front_canary = kFrontCanary,
                .user_size = static_cast<std::uint64_t>(size),
                .alignment = static_cast<std::uint64_t>(eff_align),
                .prev_header = last_header_offset_,
            };
            // memcpy evita cualquier riesgo de strict aliasing o acceso desalineado.
            std::memcpy(base_ + hdr_offset, &hdr, sizeof(DebugHeader));
            if (size > 0u) {
                std::memset(base_ + user_offset, kAllocPoison, size);
            }
            const std::uint64_t back = kBackCanary;
            std::memcpy(base_ + after_user, &back, sizeof(std::uint64_t));
            last_header_offset_ = static_cast<std::uint64_t>(hdr_offset);
        }

        offset_ = new_offset;
        if (offset_ > peak_offset_) {
            peak_offset_ = offset_;
        }
        ++allocation_count_;
        return static_cast<void*>(base_ + user_offset);
    }

    // Construye T en la arena; registra su destructor LIFO si no es trivial.
    // Garantía fuerte ante excepciones: si el constructor lanza, rebobina todo
    // (incluidas posibles sub-reservas hechas dentro del constructor de T).
    template <typename T, typename... Args>
        requires std::constructible_from<T, Args...> && std::is_nothrow_destructible_v<T>
    [[nodiscard]] T* create(Args&&... args) {
        const Marker saved = mark();

        DtorNode* node = nullptr;
        if constexpr (!std::is_trivially_destructible_v<T>) {
            void* node_mem = allocate_raw(sizeof(DtorNode), alignof(DtorNode));
            if (node_mem == nullptr) {
                return nullptr;
            }
            node = static_cast<DtorNode*>(node_mem);
        }

        void* obj_mem = allocate_raw(sizeof(T), alignof(T));
        if (obj_mem == nullptr) {
            (void)rewind(saved);
            return nullptr;
        }

        T* obj = nullptr;
        try {
            obj = std::construct_at(static_cast<T*>(obj_mem), std::forward<Args>(args)...);
        } catch (...) {
            (void)rewind(saved);
            throw;
        }

        if constexpr (!std::is_trivially_destructible_v<T>) {
            std::construct_at(node, DtorNode{
                .destroy = [](void* p) noexcept {
                    std::destroy_at(static_cast<T*>(p));
                },
                .object = obj,
                .prev = dtor_head_,
            });
            dtor_head_ = node;
        }
        return obj;
    }

    // Reserva un arreglo de tipos trivialmente destructibles protegiendo el producto.
    template <typename T>
        requires std::is_trivially_destructible_v<T>
    [[nodiscard]] T* allocate_array(std::size_t count) noexcept {
        if (count == 0u) {
            return nullptr;
        }
        std::size_t bytes = 0u;
        if (!checked_mul(count, sizeof(T), bytes)) {
            return nullptr;
        }
        return static_cast<T*>(allocate_raw(bytes, alignof(T)));
    }

    [[nodiscard]] Marker mark() const noexcept {
        Marker m;
        m.offset = offset_;
        m.allocation_count = allocation_count_;
        m.last_header_offset = last_header_offset_;
        m.generation = generation_;
        m.dtor_head = dtor_head_;
        return m;
    }

    [[nodiscard]] bool rewind(const Marker& m) noexcept {
        if (m.generation != generation_ ||
            m.offset > offset_ ||
            m.allocation_count > allocation_count_) {
            return false;
        }

        run_destructors_until(m.dtor_head);

        if (enable_guards_ && offset_ > m.offset) {
            std::memset(base_ + m.offset, kFreePoison, offset_ - m.offset);
        }

        offset_ = m.offset;
        allocation_count_ = m.allocation_count;
        last_header_offset_ = m.last_header_offset;
        return true;
    }

    // Reinicia la arena completa conservando peak_offset_ como métrica histórica.
    void reset() noexcept {
        run_destructors_until(nullptr);
        if (enable_guards_) {
            std::memset(base_, kFreePoison, capacity_);
        }
        offset_ = 0u;
        allocation_count_ = 0u;
        last_header_offset_ = kNoHeader;
        ++generation_;
    }

    // Recorre la cadena de cabeceras hacia atrás exigiendo monotonicidad estricta
    // para detectar underflows, overflows, corrupción de enlaces y solapamientos.
    [[nodiscard]] IntegrityReport verify_integrity() const noexcept {
        if (!enable_guards_) {
            return IntegrityReport{true, 0u, "Guards deshabilitados"};
        }

        std::uint64_t cur = last_header_offset_;
        std::size_t prev_limit = offset_;
        std::size_t checked = 0u;
        const std::uintptr_t base_addr = reinterpret_cast<std::uintptr_t>(base_);

        while (cur != kNoHeader) {
            if (checked >= allocation_count_) {
                return IntegrityReport{false, checked, "Ciclo o conteo inconsistente"};
            }
            if (cur > static_cast<std::uint64_t>(capacity_)) {
                return IntegrityReport{false, checked, "Offset de cabecera fuera de rango"};
            }
            const std::size_t hdr_off = static_cast<std::size_t>(cur);
            if ((capacity_ - hdr_off) < sizeof(DebugHeader) ||
                (hdr_off + sizeof(DebugHeader)) > prev_limit) {
                return IntegrityReport{false, checked, "Enlace prev_header corrupto"};
            }

            DebugHeader hdr{};
            std::memcpy(&hdr, base_ + hdr_off, sizeof(DebugHeader));
            if (hdr.front_canary != kFrontCanary) {
                return IntegrityReport{false, checked, "Underflow: front canary corrupto"};
            }

            const std::size_t align_val = static_cast<std::size_t>(hdr.alignment);
            const std::size_t user_off = hdr_off + sizeof(DebugHeader);
            if (!is_power_of_two(align_val) ||
                ((base_addr + static_cast<std::uintptr_t>(user_off)) &
                 (static_cast<std::uintptr_t>(align_val) - 1u)) != 0u) {
                return IntegrityReport{false, checked, "Alineación registrada corrupta"};
            }

            if (hdr.user_size > static_cast<std::uint64_t>(capacity_ - user_off)) {
                return IntegrityReport{false, checked, "user_size corrupto en cabecera"};
            }
            const std::size_t footer_off = user_off + static_cast<std::size_t>(hdr.user_size);
            if ((capacity_ - footer_off) < sizeof(std::uint64_t) ||
                (footer_off + sizeof(std::uint64_t)) > prev_limit) {
                return IntegrityReport{false, checked, "Footer fuera de rango o solapado"};
            }

            std::uint64_t back = 0u;
            std::memcpy(&back, base_ + footer_off, sizeof(std::uint64_t));
            if (back != kBackCanary) {
                return IntegrityReport{false, checked, "Overflow: back canary corrupto"};
            }

            ++checked;
            prev_limit = hdr_off;
            cur = hdr.prev_header;
        }

        if (checked != allocation_count_) {
            return IntegrityReport{false, checked, "Discrepancia en allocation_count"};
        }
        return IntegrityReport{true, checked, "OK"};
    }

    [[nodiscard]] Stats stats() const noexcept {
        return Stats{
            .capacity_bytes = capacity_,
            .used_bytes = offset_,
            .peak_bytes = peak_offset_,
            .remaining_bytes = capacity_ - offset_,
            .allocation_count = allocation_count_,
            .guards_enabled = enable_guards_,
        };
    }

private:
    void run_destructors_until(DtorNode* target) noexcept {
        while (dtor_head_ != target) {
            DtorNode* node = dtor_head_;
            dtor_head_ = node->prev;
            node->destroy(node->object);
        }
    }

    std::byte* base_{nullptr};
    std::size_t capacity_{0u};
    std::size_t base_alignment_{64u};
    std::size_t offset_{0u};
    std::size_t peak_offset_{0u};
    std::size_t allocation_count_{0u};
    std::uint64_t last_header_offset_{kNoHeader};
    std::uint64_t generation_{1u};
    DtorNode* dtor_head_{nullptr};
    bool enable_guards_{true};
};

// ---------------------------------------------------------------------------
// 3. ArenaStlAllocator: adaptador C++20 para contenedores estándar (STL)
// ---------------------------------------------------------------------------
template <typename T>
class ArenaStlAllocator {
public:
    using value_type = T;

    explicit ArenaStlAllocator(ArenaAllocator& arena) noexcept : arena_(&arena) {}

    template <typename U>
    ArenaStlAllocator(const ArenaStlAllocator<U>& other) noexcept
        : arena_(other.arena()) {}

    [[nodiscard]] T* allocate(std::size_t n) {
        if (n == 0u) {
            return nullptr;
        }
        std::size_t bytes = 0u;
        if (!checked_mul(n, sizeof(T), bytes)) {
            throw std::bad_alloc{};
        }
        void* mem = arena_->allocate_raw(bytes, alignof(T));
        if (mem == nullptr) {
            throw std::bad_alloc{};
        }
        return static_cast<T*>(mem);
    }

    void deallocate(T*, std::size_t) noexcept {
        // Las arenas lineales no liberan individualmente: se reclaima por Scope/reset.
    }

    [[nodiscard]] ArenaAllocator* arena() const noexcept { return arena_; }

private:
    ArenaAllocator* arena_;
};

template <typename T, typename U>
[[nodiscard]] bool operator==(
    const ArenaStlAllocator<T>& a, const ArenaStlAllocator<U>& b) noexcept {
    return a.arena() == b.arena();
}

// ---------------------------------------------------------------------------
// 4. SlabPool: pool de bloques fijos O(1) con detección de double-free y UAF
// ---------------------------------------------------------------------------
enum class FreeStatus : std::uint8_t {
    Ok = 0,
    NullPointer,
    OutOfBounds,
    Misaligned,
    DoubleFree,
    CorruptedCanary,
    QuarantinedSlot
};

class SlabPool {
private:
    struct SlotHeader {
        std::uint64_t front_canary;
        std::uint64_t state_magic;
    };
    static_assert(sizeof(SlotHeader) == 16u);
    static_assert(alignof(SlotHeader) == 8u);

    enum class SlotState : std::uint8_t {
        Free = 0,
        InUse = 1,
        Quarantined = 2
    };

public:
    struct Stats {
        std::size_t slot_size{0};
        std::size_t slot_alignment{0};
        std::size_t slot_stride{0};
        std::size_t total_slots{0};
        std::size_t active_slots{0};
        std::size_t free_slots{0};
        std::size_t quarantined_slots{0};
        std::size_t total_bytes{0};
        bool guards_enabled{false};
    };

    SlabPool(
        std::size_t slot_size,
        std::size_t slot_alignment,
        std::size_t slot_count,
        bool enable_guards = true)
        : slot_size_(slot_size),
          slot_alignment_(slot_alignment),
          slot_count_(slot_count),
          enable_guards_(enable_guards),
          states_(slot_count, SlotState::Free) {
        if (slot_size == 0u || slot_count == 0u) {
            throw std::invalid_argument("slot_size y slot_count deben ser mayores que 0.");
        }
        if (!is_power_of_two(slot_alignment)) {
            throw std::invalid_argument("slot_alignment debe ser potencia de 2.");
        }

        const std::size_t user_region = std::max<std::size_t>(slot_size_, sizeof(std::size_t));
        const std::size_t min_align = enable_guards_ ? alignof(SlotHeader) : alignof(std::size_t);
        eff_align_ = std::max<std::size_t>(slot_alignment_, min_align);

        if (enable_guards_) {
            if (!checked_align_up(sizeof(SlotHeader), eff_align_, user_offset_in_slot_)) {
                throw std::overflow_error("Overflow calculando offset de slot.");
            }
        } else {
            user_offset_in_slot_ = 0u;
        }

        const std::size_t footer_bytes = enable_guards_ ? sizeof(std::uint64_t) : 0u;
        std::size_t raw_slot = 0u;
        if (!checked_add(user_offset_in_slot_, user_region, raw_slot) ||
            !checked_add(raw_slot, footer_bytes, raw_slot) ||
            !checked_align_up(raw_slot, eff_align_, slot_stride_) ||
            !checked_mul(slot_stride_, slot_count_, total_bytes_)) {
            throw std::overflow_error("Overflow calculando tamaño total de SlabPool.");
        }

        base_ = static_cast<std::byte*>(
            ::operator new(total_bytes_, std::align_val_t(eff_align_)));

        // Inicializar free-list intrusiva (0 -> 1 -> ... -> N-1 -> kNoSlot).
        for (std::size_t i = 0u; i < slot_count_; ++i) {
            const std::size_t user_off = slot_user_offset(i);
            if (enable_guards_) {
                write_slot_header(i, kSlotFreeMagic);
                std::memset(base_ + user_off, kFreePoison, user_region);
                write_slot_footer(i);
            }
            const std::size_t next = (i + 1u < slot_count_) ? (i + 1u) : kNoSlot;
            std::memcpy(base_ + user_off, &next, sizeof(std::size_t));
        }
        free_head_ = 0u;
    }

    SlabPool(const SlabPool&) = delete;
    SlabPool& operator=(const SlabPool&) = delete;
    SlabPool(SlabPool&&) = delete;
    SlabPool& operator=(SlabPool&&) = delete;

    ~SlabPool() noexcept {
        if (base_ != nullptr) {
            ::operator delete(base_, std::align_val_t(eff_align_));
            base_ = nullptr;
        }
    }

    [[nodiscard]] void* allocate() noexcept {
        if (free_head_ == kNoSlot) {
            return nullptr;
        }

        const std::size_t idx = free_head_;
        if (idx >= slot_count_ || states_[idx] != SlotState::Free) {
            return nullptr; // Free-list dañada: fallar cerrado
        }
        if (enable_guards_ && !verify_slot_canaries(idx, kSlotFreeMagic)) {
            states_[idx] = SlotState::Quarantined;
            ++quarantined_count_;
            return nullptr;
        }

        const std::size_t user_off = slot_user_offset(idx);
        std::size_t next_idx = kNoSlot;
        std::memcpy(&next_idx, base_ + user_off, sizeof(std::size_t));

        free_head_ = next_idx;
        states_[idx] = SlotState::InUse;
        ++active_count_;

        if (enable_guards_) {
            write_slot_header(idx, kSlotLiveMagic);
            std::memset(base_ + user_off, kAllocPoison, slot_size_);
            write_slot_footer(idx);
        }
        return static_cast<void*>(base_ + user_off);
    }

    [[nodiscard]] FreeStatus deallocate(void* ptr) noexcept {
        std::size_t idx = 0u;
        const FreeStatus addr_st = resolve_slot_index(ptr, idx);
        if (addr_st != FreeStatus::Ok) {
            return addr_st;
        }

        if (states_[idx] == SlotState::Free) {
            return FreeStatus::DoubleFree;
        }
        if (states_[idx] == SlotState::Quarantined) {
            return FreeStatus::QuarantinedSlot;
        }

        if (enable_guards_ && !verify_slot_canaries(idx, kSlotLiveMagic)) {
            // No reintroducir un slot dañado en la free-list: poner en cuarentena.
            states_[idx] = SlotState::Quarantined;
            --active_count_;
            ++quarantined_count_;
            return FreeStatus::CorruptedCanary;
        }

        const std::size_t user_off = slot_user_offset(idx);
        if (enable_guards_) {
            write_slot_header(idx, kSlotFreeMagic);
            const std::size_t user_region =
                std::max<std::size_t>(slot_size_, sizeof(std::size_t));
            std::memset(base_ + user_off, kFreePoison, user_region);
            write_slot_footer(idx);
        }

        std::memcpy(base_ + user_off, &free_head_, sizeof(std::size_t));
        free_head_ = idx;
        states_[idx] = SlotState::Free;
        --active_count_;
        return FreeStatus::Ok;
    }

    template <typename T, typename... Args>
        requires std::constructible_from<T, Args...> && std::is_nothrow_destructible_v<T>
    [[nodiscard]] T* create(Args&&... args) {
        if (sizeof(T) > slot_size_ || alignof(T) > slot_alignment_) {
            return nullptr;
        }
        void* mem = allocate();
        if (mem == nullptr) {
            return nullptr;
        }
        try {
            return std::construct_at(static_cast<T*>(mem), std::forward<Args>(args)...);
        } catch (...) {
            (void)deallocate(mem);
            throw;
        }
    }

    // Valida propiedad, estado y canaries ANTES de invocar ~T(), evitando doble destrucción.
    template <typename T>
        requires std::is_nothrow_destructible_v<T>
    [[nodiscard]] FreeStatus destroy(T* ptr) noexcept {
        std::size_t idx = 0u;
        const FreeStatus addr_st = resolve_slot_index(ptr, idx);
        if (addr_st != FreeStatus::Ok) {
            return addr_st;
        }
        if (states_[idx] == SlotState::Free) {
            return FreeStatus::DoubleFree;
        }
        if (states_[idx] == SlotState::Quarantined) {
            return FreeStatus::QuarantinedSlot;
        }
        if (enable_guards_ && !verify_slot_canaries(idx, kSlotLiveMagic)) {
            return deallocate(ptr); // Pasa el slot a cuarentena sin ejecutar ~T()
        }

        std::destroy_at(ptr);
        return deallocate(ptr);
    }

    [[nodiscard]] IntegrityReport verify_integrity() const noexcept {
        std::size_t checked = 0u;
        if (enable_guards_) {
            for (std::size_t i = 0u; i < slot_count_; ++i) {
                if (states_[i] == SlotState::InUse) {
                    if (!verify_slot_canaries(i, kSlotLiveMagic)) {
                        return IntegrityReport{false, checked, "Canary corrupto en slot activo"};
                    }
                    ++checked;
                } else if (states_[i] == SlotState::Free) {
                    if (!verify_slot_canaries(i, kSlotFreeMagic)) {
                        return IntegrityReport{false, checked, "Canary corrupto en slot libre"};
                    }
                    ++checked;
                }
            }
        }

        // Recorrer la free-list garantiza detectar ciclos, pérdida de nodos o UAF.
        const std::size_t expected_free = slot_count_ - active_count_ - quarantined_count_;
        std::size_t visited = 0u;
        std::size_t cur = free_head_;
        while (cur != kNoSlot) {
            if (cur >= slot_count_) {
                return IntegrityReport{false, visited, "Índice fuera de rango en free-list"};
            }
            if (states_[cur] != SlotState::Free) {
                return IntegrityReport{false, visited, "Nodo no libre dentro de free-list"};
            }
            if (visited >= expected_free) {
                return IntegrityReport{false, visited, "Ciclo o corrupción en free-list"};
            }
            ++visited;
            std::size_t next = kNoSlot;
            std::memcpy(&next, base_ + slot_user_offset(cur), sizeof(std::size_t));
            cur = next;
        }

        if (visited != expected_free) {
            return IntegrityReport{false, visited, "Conteo de nodos libres inconsistente"};
        }
        return IntegrityReport{true, checked, "OK"};
    }

    [[nodiscard]] Stats stats() const noexcept {
        return Stats{
            .slot_size = slot_size_,
            .slot_alignment = slot_alignment_,
            .slot_stride = slot_stride_,
            .total_slots = slot_count_,
            .active_slots = active_count_,
            .free_slots = slot_count_ - active_count_ - quarantined_count_,
            .quarantined_slots = quarantined_count_,
            .total_bytes = total_bytes_,
            .guards_enabled = enable_guards_,
        };
    }

private:
    [[nodiscard]] std::size_t slot_user_offset(std::size_t idx) const noexcept {
        return idx * slot_stride_ + user_offset_in_slot_;
    }

    void write_slot_header(std::size_t idx, std::uint64_t state_magic) noexcept {
        const std::size_t hdr_off = slot_user_offset(idx) - sizeof(SlotHeader);
        const SlotHeader hdr{kFrontCanary, state_magic};
        std::memcpy(base_ + hdr_off, &hdr, sizeof(SlotHeader));
    }

    void write_slot_footer(std::size_t idx) noexcept {
        const std::size_t footer_off = slot_user_offset(idx) + slot_size_;
        const std::uint64_t back = kBackCanary;
        std::memcpy(base_ + footer_off, &back, sizeof(std::uint64_t));
    }

    [[nodiscard]] bool verify_slot_canaries(
        std::size_t idx, std::uint64_t expected_state) const noexcept {
        const std::size_t user_off = slot_user_offset(idx);
        const std::size_t hdr_off = user_off - sizeof(SlotHeader);
        const std::size_t footer_off = user_off + slot_size_;

        SlotHeader hdr{};
        std::memcpy(&hdr, base_ + hdr_off, sizeof(SlotHeader));
        if (hdr.front_canary != kFrontCanary || hdr.state_magic != expected_state) {
            return false;
        }

        std::uint64_t back = 0u;
        std::memcpy(&back, base_ + footer_off, sizeof(std::uint64_t));
        return back == kBackCanary;
    }

    [[nodiscard]] FreeStatus resolve_slot_index(
        const void* ptr, std::size_t& out_idx) const noexcept {
        if (ptr == nullptr) {
            return FreeStatus::NullPointer;
        }
        const std::uintptr_t addr = reinterpret_cast<std::uintptr_t>(ptr);
        const std::uintptr_t base_addr = reinterpret_cast<std::uintptr_t>(base_);
        const std::uintptr_t first_user =
            base_addr + static_cast<std::uintptr_t>(user_offset_in_slot_);
        const std::uintptr_t end_addr =
            base_addr + static_cast<std::uintptr_t>(total_bytes_);

        if (addr < first_user || addr >= end_addr) {
            return FreeStatus::OutOfBounds;
        }
        const std::size_t rel = static_cast<std::size_t>(addr - first_user);
        if ((rel % slot_stride_) != 0u) {
            return FreeStatus::Misaligned;
        }
        const std::size_t idx = rel / slot_stride_;
        if (idx >= slot_count_) {
            return FreeStatus::OutOfBounds;
        }
        out_idx = idx;
        return FreeStatus::Ok;
    }

    std::byte* base_{nullptr};
    std::size_t slot_size_{0u};
    std::size_t slot_alignment_{0u};
    std::size_t eff_align_{0u};
    std::size_t user_offset_in_slot_{0u};
    std::size_t slot_stride_{0u};
    std::size_t slot_count_{0u};
    std::size_t total_bytes_{0u};
    std::size_t free_head_{kNoSlot};
    std::size_t active_count_{0u};
    std::size_t quarantined_count_{0u};
    bool enable_guards_{true};
    std::vector<SlotState> states_{};
};

} // namespace custom_mem

// ---------------------------------------------------------------------------
// 5. Suite de pruebas autocontenida (alineación, overflow, LIFO, corrupción)
// ---------------------------------------------------------------------------
namespace {

void require(bool condition, const char* msg) {
    if (!condition) {
        throw std::runtime_error(msg);
    }
}

bool is_aligned(const void* ptr, std::size_t alignment) noexcept {
    return (reinterpret_cast<std::uintptr_t>(ptr) & (alignment - 1u)) == 0u;
}

struct TrackedObj {
    int id;
    std::vector<int>* log;

    TrackedObj(int v, std::vector<int>* l) : id(v), log(l) {}
    ~TrackedObj() noexcept {
        if (log != nullptr) {
            log->push_back(id);
        }
    }
};

struct ThrowingObj {
    ArenaAllocator* arena;
    std::vector<int>* log;

    ThrowingObj(ArenaAllocator* a, std::vector<int>* l) : arena(a), log(l) {
        // Sub-reserva anidada dentro del constructor antes de lanzar excepción.
        TrackedObj* inner = arena->create<TrackedObj>(999, log);
        require(inner != nullptr, "Fallo en sub-reserva anidada");
        throw std::runtime_error("Fallo simulado en constructor");
    }
    ~ThrowingObj() noexcept = default;
};

} // namespace

int main() {
    using namespace custom_mem;

    // [1] Arena: alineación, potencias inválidas y protección contra integer overflow
    {
        ArenaAllocator arena(4096u, 64u, true);
        for (std::size_t al : {1u, 8u, 16u, 32u, 64u}) {
            void* p = arena.allocate_raw(13u, al);
            require(p != nullptr && is_aligned(p, al), "Alineación incorrecta en Arena");
        }
        require(arena.allocate_raw(16u, 0u) == nullptr, "Debió rechazar alineación 0");
        require(arena.allocate_raw(16u, 12u) == nullptr, "Debió rechazar no potencia de 2");
        require(arena.allocate_raw(std::numeric_limits<std::size_t>::max(), 16u) == nullptr,
                "Overflow no bloqueado en allocate_raw");
        require(arena.allocate_array<std::uint64_t>(
                    std::numeric_limits<std::size_t>::max() / 4u) == nullptr,
                "Overflow no bloqueado en allocate_array");
        require(arena.verify_integrity().ok, "Integridad inesperadamente dañada en [1]");
        std::cout << "[1] Arena alineación y protección overflow: OK\n";
    }

    // [2] Arena: Scope RAII, orden LIFO de destructores y rollback ante excepción
    {
        ArenaAllocator arena(4096u, 64u, true);
        std::vector<int> dtor_log;

        TrackedObj* first = arena.create<TrackedObj>(1, &dtor_log);
        require(first != nullptr && first->id == 1, "Fallo create #1");

        const auto before_throw = arena.stats();
        bool caught = false;
        try {
            (void)arena.create<ThrowingObj>(&arena, &dtor_log);
        } catch (const std::runtime_error&) {
            caught = true;
        }
        require(caught, "Debió propagarse excepción del constructor");
        require(dtor_log.size() == 1u && dtor_log[0] == 999,
                "Sub-objeto anidado no se destruyó en rollback");
        require(arena.stats().used_bytes == before_throw.used_bytes,
                "Fuga de bytes tras excepción en create()");
        dtor_log.clear();

        {
            ArenaAllocator::Scope inner(arena);
            require(arena.create<TrackedObj>(2, &dtor_log) != nullptr, "Fallo create #2");
            require(arena.create<TrackedObj>(3, &dtor_log) != nullptr, "Fallo create #3");
            require(dtor_log.empty(), "No debieron destruirse objetos antes de salir de Scope");
        }
        require(dtor_log.size() == 2u && dtor_log[0] == 3 && dtor_log[1] == 2,
                "Orden LIFO incorrecto en Scope");

        arena.reset();
        require(dtor_log.size() == 3u && dtor_log[2] == 1,
                "reset() no ejecutó destructor del objeto #1");
        require(arena.stats().used_bytes == 0u && arena.stats().peak_bytes > 0u,
                "Métricas tras reset() incorrectas");
        std::cout << "[2] Arena Scope RAII, LIFO y exception safety: OK\n";
    }

    // [3] Arena: detección exacta de overflow y underflow con canaries
    {
        ArenaAllocator arena(2048u, 64u, true);
        auto* buf = static_cast<std::byte*>(arena.allocate_raw(16u, 16u));
        require(buf != nullptr, "Reserva falló en [3]");

        // Simular overflow de 1 byte hacia el footer (dentro del buffer padre -> sin UB).
        const std::byte orig_after = buf[16];
        buf[16] ^= std::byte{0xFF};
        auto rep_over = arena.verify_integrity();
        require(!rep_over.ok, "Debió detectar overflow de 1 byte");
        buf[16] = orig_after;
        require(arena.verify_integrity().ok, "Integridad no se restauró");

        // Simular underflow de 1 byte hacia la cabecera previa.
        const std::byte orig_before = buf[-1];
        buf[-1] ^= std::byte{0xFF};
        auto rep_under = arena.verify_integrity();
        require(!rep_under.ok, "Debió detectar underflow de 1 byte");
        buf[-1] = orig_before;
        require(arena.verify_integrity().ok, "Integridad no se restauró tras underflow");
        std::cout << "[3] Arena detección de overflow/underflow con canaries: OK\n";
    }

    // [4] ArenaStlAllocator: std::vector y std::basic_string (forzando bypass de SSO)
    {
        ArenaAllocator arena(8192u, 64u, true);
        using ArenaString =
            std::basic_string<char, std::char_traits<char>, ArenaStlAllocator<char>>;

        {
            ArenaAllocator::Scope scope(arena);
            ArenaStlAllocator<int> int_alloc(arena);
            ArenaStlAllocator<char> char_alloc(arena);

            {
                std::vector<int, ArenaStlAllocator<int>> nums(int_alloc);
                nums.reserve(64u);
                for (int i = 0; i < 64; ++i) {
                    nums.push_back(i * 3);
                }
                require(nums[63] == 189, "Valor incorrecto en vector sobre arena");

                ArenaString text(
                    "Cadena suficientemente larga para superar SSO y vivir dentro de la arena.",
                    char_alloc);
                require(text.size() > 60u, "Longitud inesperada en ArenaString");
                require(arena.stats().used_bytes > 0u, "La arena no recibió reservas STL");
            }
        }
        require(arena.stats().used_bytes == 0u, "Scope no liberó reservas STL");
        require(arena.verify_integrity().ok, "Integridad tras uso STL corrupta");
        std::cout << "[4] ArenaStlAllocator (vector + string): OK\n";
    }

    // [5] SlabPool: O(1) alloc/free, capacidad exacta y estrés (50,000 ciclos)
    {
        SlabPool pool(19u, 32u, 16u, true); // Tamaño impar + alineación 32 bytes
        std::vector<void*> ptrs;
        ptrs.reserve(16u);
        for (int i = 0; i < 16; ++i) {
            void* p = pool.allocate();
            require(p != nullptr && is_aligned(p, 32u), "Slot nulo o desalineado");
            ptrs.push_back(p);
        }
        require(pool.allocate() == nullptr, "El pool lleno no debió conceder otro slot");

        for (void* p : ptrs) {
            require(pool.deallocate(p) == FreeStatus::Ok, "Fallo liberando slot válido");
        }
        require(pool.stats().free_slots == 16u && pool.stats().active_slots == 0u,
                "Conteo incorrecto tras devolver todos los slots");

        for (int iter = 0; iter < 50'000; ++iter) {
            void* a = pool.allocate();
            void* b = pool.allocate();
            require(a != nullptr && b != nullptr && a != b, "Slots duplicados en estrés");
            require(pool.deallocate(a) == FreeStatus::Ok, "Fallo liberando a");
            require(pool.deallocate(b) == FreeStatus::Ok, "Fallo liberando b");
        }
        require(pool.verify_integrity().ok, "Integridad de SlabPool falló tras estrés");
        std::cout << "[5] SlabPool capacidad exacta, alineación 32B y 50k ciclos: OK\n";
    }

    // [6] SlabPool: validación de punteros, double-free, corrupción + cuarentena y UAF
    {
        SlabPool pool(24u, 16u, 4u, true);
        int stack_var = 7;
        require(pool.deallocate(nullptr) == FreeStatus::NullPointer, "nullptr mal manejado");
        require(pool.deallocate(&stack_var) == FreeStatus::OutOfBounds,
                "Puntero externo no rechazado");

        auto* p1 = static_cast<std::byte*>(pool.allocate());
        require(p1 != nullptr, "Fallo alloc p1");
        require(pool.deallocate(p1 + 1) == FreeStatus::Misaligned,
                "Puntero desalineado no rechazado");

        require(pool.deallocate(p1) == FreeStatus::Ok, "Fallo free p1");
        require(pool.deallocate(p1) == FreeStatus::DoubleFree,
                "Double-free no detectado");

        // Simular overflow de 1 byte en slot activo -> debe entrar en cuarentena.
        auto* p2 = static_cast<std::byte*>(pool.allocate());
        require(p2 != nullptr, "Fallo alloc p2");
        p2[24] ^= std::byte{0x01};
        require(pool.deallocate(p2) == FreeStatus::CorruptedCanary,
                "Corrupción de canary no detectada en deallocate");
        require(pool.deallocate(p2) == FreeStatus::QuarantinedSlot,
                "El slot corrupto no quedó en cuarentena");
        require(pool.stats().quarantined_slots == 1u, "Conteo de cuarentena incorrecto");
        require(pool.verify_integrity().ok, "Pool con slot en cuarentena debe seguir sano");

        // Simular use-after-free corrompiendo el enlace free-list de un slot libre.
        void* p3 = pool.allocate();
        require(pool.deallocate(p3) == FreeStatus::Ok, "Fallo free p3");
        const std::size_t bogus_next = 9999u;
        std::memcpy(p3, &bogus_next, sizeof(bogus_next));
        require(!pool.verify_integrity().ok,
                "verify_integrity() debió detectar corrupción UAF en free-list");
        std::cout << "[6] SlabPool double-free, cuarentena y detección UAF: OK\n";
    }

    // [7] SlabPool: create/destroy RAII y bloqueo de doble destrucción
    {
        SlabPool pool(sizeof(TrackedObj), alignof(TrackedObj), 4u, true);
        std::vector<int> log;

        TrackedObj* obj = pool.create<TrackedObj>(42, &log);
        require(obj != nullptr, "Fallo pool.create");
        require(pool.destroy(obj) == FreeStatus::Ok, "Fallo pool.destroy");
        require(log.size() == 1u && log[0] == 42, "No se invocó ~TrackedObj");
        require(pool.destroy(obj) == FreeStatus::DoubleFree,
                "No se bloqueó doble destrucción");
        require(log.size() == 1u, "~TrackedObj se ejecutó dos veces");
        std::cout << "[7] SlabPool create/destroy RAII y doble destrucción: OK\n";
    }

    return 0;
}
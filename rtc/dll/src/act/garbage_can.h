// Copyright (C) 1998-2025 Object Vision b.v. 
// License: GNU GPL 3
/////////////////////////////////////////////////////////////////////////////

#if defined(_MSC_VER)
#pragma once
#endif

#if !defined(__RTC_ACT_GARBAGE_CAN_H)
#define __RTC_ACT_GARBAGE_CAN_H

#include <vector>
#include <typeindex>
#include <typeinfo>
#include <unordered_map>
#include <cstddef>
#include <cassert>
#include <functional>
#include <memory>
#include <new>
#include <cstring>
#include <algorithm>

// ---------------------------------------------------------------------- garbage_can
// Deferred destruction: objects are placement-constructed into per-type bins and destroyed at clear()
// or at the can's end of life. On growth and on merge_from the objects are MOVED (move constructor,
// then destructor of the source), so T must be move constructible and must not register its own
// address anywhere: a moved object lives at a new address.
//
// Constructing, moving and clearing a can allocate nothing, and room made with reserve() is used by
// later adds without allocating: OperationContext::separateResources fills a can under cs_ThreadMessing
// inside the noexcept onEnd, where a refused allocation ended the process (#1418). The bins are
// therefore a vector, searched by type: an MSVC std::unordered_map allocates when it is constructed
// and when it is moved. A can holds a handful of types, so the search is short.

class garbage_can {
    struct alignas(16) Block {
        std::byte data[16];
    };

    using destroy_fn  = void (*)(std::byte* base, std::size_t count) noexcept;
    using relocate_fn = void (*)(std::byte* src, std::byte* dst, std::size_t count) noexcept;

    struct TypeBin {
        const std::type_info* type = nullptr;
        std::vector<Block> storage;
        std::size_t count = 0;
        std::size_t reserved = 0; // room promised by reserve() beyond count, which ensure_capacity keeps
        std::size_t stride = 0;
        destroy_fn destroy = nullptr;
        // Moves count objects from src to dst by their move constructor and destroys the sources. The
        // objects are relocated on growth (ensure_capacity) and on merge_from; a bytewise move would
        // only be right for trivially relocatable types.
        relocate_fn relocate = nullptr;

        TypeBin() = default;
        TypeBin(TypeBin&&) noexcept = default;
        TypeBin& operator=(TypeBin&&) noexcept = default;

        TypeBin(const TypeBin&) = delete;
        TypeBin& operator=(const TypeBin&) = delete;

        void* get_slot(std::size_t i) {
            return static_cast<void*>(reinterpret_cast<std::byte*>(storage.data()) + i * stride);
        }

        void ensure_capacity(std::size_t min_count) {
            std::size_t required_bytes = min_count * stride;
            std::size_t required_blocks = (required_bytes + sizeof(Block) - 1) / sizeof(Block);
            if (storage.capacity() < required_blocks) {
                // Growing means a new buffer: the objects already added are moved into it by their own
                // move constructor, never bytewise as vector::reserve would do. Only a trivially
                // relocatable type survives a bytewise move; a std::list or an MSVC std::function would not.
                std::vector<Block> grown;
                grown.reserve(std::max(2 * storage.capacity(), required_blocks));
                grown.resize(required_blocks);
                if (count && relocate)
                    relocate(reinterpret_cast<std::byte*>(storage.data()), reinterpret_cast<std::byte*>(grown.data()), count);
                storage.swap(grown);
                return;
            }
            if (storage.size() < required_blocks) {
                storage.resize(required_blocks);
            }
        }
    };

    std::vector<TypeBin> bins;

    TypeBin* find_bin(const std::type_info& type) noexcept {
        for (auto& bin : bins)
            if (*bin.type == type)
                return &bin;
        return nullptr;
    }

    template<typename T>
    TypeBin& get_or_add_bin() {
        static_assert(std::is_move_constructible_v<T>);
        static_assert(std::is_destructible_v<T>);
        static_assert(alignof(T) <= 16, "T exceeds max supported alignment");

        if (auto bin = find_bin(typeid(T)))
            return *bin;

        auto& bin = bins.emplace_back();
        constexpr std::size_t stride = std::max(sizeof(T), alignof(T));
        bin.type = &typeid(T);
        bin.stride = stride;
        bin.destroy = [](std::byte* base, std::size_t count) noexcept {
            constexpr std::size_t stride = std::max(sizeof(T), alignof(T));

            while (count--)
            {
                T* ptr = reinterpret_cast<T*>(base);
                ptr->~T();
                base += stride;
            }
        };
        bin.relocate = [](std::byte* src, std::byte* dst, std::size_t count) noexcept {
            constexpr std::size_t stride = std::max(sizeof(T), alignof(T));

            while (count--)
            {
                T* obj = reinterpret_cast<T*>(src);
                new (dst) T(std::move(*obj));
                obj->~T();
                src += stride;
                dst += stride;
            }
        };
        return bin;
    }


public:

    template<typename T>
    struct type_bin_handle {
        TypeBin* bin;

        void add(T&& obj) {
            assert(bin);
            bin->ensure_capacity(bin->count + 1);
            void* dest = bin->get_slot(bin->count);
            new (dest) T(std::move(obj));
            ++bin->count;
            if (bin->reserved)
                --bin->reserved;
        }
    };


    garbage_can() noexcept = default;
    ~garbage_can() { clear(); }

    garbage_can(const garbage_can&) = delete;
    garbage_can& operator=(const garbage_can&) = delete;

    garbage_can(garbage_can&&) noexcept = default;
    garbage_can& operator=(garbage_can&& that) noexcept
	{
		if (this != &that)
		{
			clear(); // run what this can still holds; replacing the bins outright would drop those deferred destructions
			bins = std::move(that.bins);
			that.bins.clear(); // a moved-from vector is valid but unspecified; make the source verifiably empty
		}
		return *this;
	}

    template<typename T>
    type_bin_handle<T> get_type_bin() {
        return type_bin_handle<T>{ &get_or_add_bin<T>() };
    }

    template<typename T>
    void add(T&& obj) {
		get_type_bin<T>().add(std::forward<T>(obj));
    }

    // Make room for extra more objects of type T on top of the room reserved before, so that that many
    // later adds of T allocate nothing. The room is made here, where a refused allocation is an ordinary
    // failure; clear() and a move-assignment to this can give it back.
    template<typename T>
    void reserve(std::size_t extra) {
        auto& bin = get_or_add_bin<T>();
        bin.reserved += extra;
        bin.ensure_capacity(bin.count + bin.reserved);
    }

    // True when the can holds no object; room made with reserve() is not an object.
    bool empty() const noexcept {
        for (const auto& bin : bins)
            if (bin.count)
                return false;
        return true;
    }

    RTC_CALL void clear() noexcept;

    void merge_from(garbage_can&& other);
};

// ---------------------------------------------------------------------- dispose_garbage
// Empties a can without nesting the emptying of the next one (PLN-A02). Releasing interest and ending an
// OperationContext each leave a can whose objects, when destroyed, release interest in the next item or
// end the next context, and so leave the next can, from inside the destructor of an object in the can
// before: along a chain of parameters that nests once per step. Called while this thread is emptying a
// can through dispose_garbage already, it puts the can on a worklist of the thread and returns; the
// outermost call empties the worklist in a loop, the can added last first. When there is no room on the
// worklist, the can is emptied in place, nested as before.
RTC_CALL void dispose_garbage(garbage_can&& can) noexcept;

// Runs func once the outermost dispose_garbage on this thread has emptied its worklist, and right away
// when this thread is not emptying one: what has to follow the disposal of a can then also follows the
// cans that wait on the worklist. A func that is waiting already is not added again; while another one
// waits, func runs right away.
RTC_CALL void after_disposal(void (*func)() noexcept) noexcept;


// Pipe-insertion operators for syntax sugar
template<std::move_constructible T>
inline void operator|=(garbage_can& gc, T&& obj) {
    gc.add(std::move(obj));
}

// Merge operator
inline void operator|=(garbage_can& gc, garbage_can&& that) {
    gc.merge_from(std::move(that));
}


#endif //!defined(__RTC_ACT_GARBAGE_CAN_H)

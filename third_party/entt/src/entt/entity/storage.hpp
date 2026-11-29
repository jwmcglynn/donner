#ifndef ENTT_ENTITY_STORAGE_HPP
#define ENTT_ENTITY_STORAGE_HPP

#include <compare>
#include <cstring>
#include <new>
#include "../config/config.h"
#include "../core/bit.hpp"
#include "../core/iterator.hpp"
#include "../core/memory.hpp"
#include "../core/type_info.hpp"
#include "../stl/concepts.hpp"
#include "../stl/cstddef.hpp"
#include "../stl/iterator.hpp"
#include "../stl/memory.hpp"
#include "../stl/tuple.hpp"
#include "../stl/type_traits.hpp"
#include "../stl/utility.hpp"
#include "../stl/vector.hpp"
#include "component.hpp"
#include "entity.hpp"
#include "fwd.hpp"
#include "sparse_set.hpp"

namespace entt {

/*! @cond ENTT_INTERNAL */
namespace internal {

template<typename Container, auto Page>
class storage_iterator final {
    template<typename, auto>
    friend class storage_iterator;

    using container_type = stl::remove_const_t<Container>;
    using alloc_traits = stl::allocator_traits<typename container_type::allocator_type>;

    using iterator_traits = stl::iterator_traits<stl::conditional_t<
        stl::is_const_v<Container>,
        typename alloc_traits::template rebind_traits<typename stl::pointer_traits<typename container_type::value_type>::element_type>::const_pointer,
        typename alloc_traits::template rebind_traits<typename stl::pointer_traits<typename container_type::value_type>::element_type>::pointer>>;

public:
    using value_type = iterator_traits::value_type;
    using pointer = iterator_traits::pointer;
    using reference = iterator_traits::reference;
    using difference_type = iterator_traits::difference_type;
    using iterator_category = stl::random_access_iterator_tag;

    constexpr storage_iterator() noexcept = default;

    constexpr storage_iterator(Container *ref, const difference_type idx) noexcept
        : payload{ref},
          offset{idx} {}

    template<stl::same_as<stl::remove_const_t<Container>> Other>
    requires stl::is_const_v<Container>
    constexpr storage_iterator(const storage_iterator<Other, Page> &other) noexcept
        : storage_iterator{other.payload, other.offset} {}

    constexpr storage_iterator &operator++() noexcept {
        return --offset, *this;
    }

    constexpr storage_iterator operator++(int) noexcept {
        const storage_iterator orig = *this;
        return ++(*this), orig;
    }

    constexpr storage_iterator &operator--() noexcept {
        return ++offset, *this;
    }

    constexpr storage_iterator operator--(int) noexcept {
        const storage_iterator orig = *this;
        return operator--(), orig;
    }

    constexpr storage_iterator &operator+=(const difference_type value) noexcept {
        offset -= value;
        return *this;
    }

    constexpr storage_iterator operator+(const difference_type value) const noexcept {
        storage_iterator copy = *this;
        return (copy += value);
    }

    constexpr storage_iterator &operator-=(const difference_type value) noexcept {
        return (*this += -value);
    }

    constexpr storage_iterator operator-(const difference_type value) const noexcept {
        return (*this + -value);
    }

    [[nodiscard]] constexpr reference operator[](const difference_type value) const noexcept {
        const auto pos = static_cast<Container::size_type>(index() - value);
        return (*payload)[pos / Page][fast_mod(static_cast<stl::size_t>(pos), Page)];
    }

    [[nodiscard]] constexpr pointer operator->() const noexcept {
        return stl::addressof(operator[](0));
    }

    [[nodiscard]] constexpr reference operator*() const noexcept {
        return operator[](0);
    }

    template<typename Other, auto Arg>
    [[nodiscard]] constexpr stl::ptrdiff_t operator-(const storage_iterator<Other, Arg> &other) const noexcept {
        // intentionally reversed due to backward iteration
        return other.offset - offset;
    }

    template<typename Other, auto Arg>
    [[nodiscard]] constexpr bool operator==(const storage_iterator<Other, Arg> &other) const noexcept {
        return offset == other.offset;
    }

    template<typename Other, auto Arg>
    [[nodiscard]] constexpr auto operator<=>(const storage_iterator<Other, Arg> &other) const noexcept {
        // intentionally reversed due to backward iteration
        return other.offset <=> offset;
    }

    [[nodiscard]] constexpr difference_type index() const noexcept {
        return offset - 1;
    }

private:
    Container *payload;
    difference_type offset;
};

template<typename It, typename... Other>
class extended_storage_iterator final {
    template<typename, typename...>
    friend class extended_storage_iterator;

public:
    using iterator_type = It;
    using value_type = decltype(stl::tuple_cat(stl::make_tuple(*stl::declval<It>()), stl::forward_as_tuple(*stl::declval<Other>()...)));
    using pointer = input_iterator_pointer<value_type>;
    using reference = value_type;
    using difference_type = stl::ptrdiff_t;
    using iterator_category = stl::input_iterator_tag;
    using iterator_concept = stl::forward_iterator_tag;

    constexpr extended_storage_iterator()
        : it{} {}

    constexpr extended_storage_iterator(iterator_type base, Other... other)
        : it{base, other...} {}

    template<typename... Args>
    requires (!stl::same_as<Other, Args> && ...) && (stl::constructible_from<Other, Args> && ...)
    constexpr extended_storage_iterator(const extended_storage_iterator<It, Args...> &other)
        : it{other.it} {}

    constexpr extended_storage_iterator &operator++() noexcept {
        return ++stl::get<It>(it), (++stl::get<Other>(it), ...), *this;
    }

    constexpr extended_storage_iterator operator++(int) noexcept {
        const extended_storage_iterator orig = *this;
        return ++(*this), orig;
    }

    [[nodiscard]] constexpr pointer operator->() const noexcept {
        return operator*();
    }

    [[nodiscard]] constexpr reference operator*() const noexcept {
        return {*stl::get<It>(it), *stl::get<Other>(it)...};
    }

    [[nodiscard]] constexpr iterator_type base() const noexcept {
        return stl::get<It>(it);
    }

    template<typename... Args>
    [[nodiscard]] constexpr bool operator==(const extended_storage_iterator<Args...> &other) const noexcept {
        return stl::get<0>(it) == stl::get<0>(other.it);
    }

private:
    stl::tuple<It, Other...> it;
};

struct raw_storage_descriptor {
    stl::size_t elem_size;
    stl::size_t elem_align;
    stl::size_t page_size;
    deletion_policy policy;
    bool is_pinned;
    bool trivial_value_init;
    void (*destroy_one)(void *) noexcept;
    void (*move_assign_and_destroy)(void *dst, void *src) noexcept;
    void (*move_construct_and_destroy)(void *dst, void *src) noexcept;
    void (*swap_elements)(void *lhs, void *rhs) noexcept;
    bool (*try_emplace_raw)(void *dst, const void *src);
};

template<typename Type, typename Entity>
[[nodiscard]] const raw_storage_descriptor &storage_descriptor_for() noexcept {
    using traits_type = component_traits<Type, Entity>;
    constexpr bool is_pinned = !(stl::is_move_constructible_v<Type> && stl::is_move_assignable_v<Type>);
    constexpr bool trivial_copy = std::is_trivially_copyable_v<Type>;
    constexpr bool trivial_dtor = stl::is_trivially_destructible_v<Type>;
    constexpr bool trivial_init = trivial_copy && std::is_trivially_default_constructible_v<Type>;

    static constexpr raw_storage_descriptor desc{
        sizeof(Type),
        alignof(Type),
        traits_type::page_size,
        deletion_policy{traits_type::in_place_delete},
        is_pinned,
        trivial_init,
        trivial_dtor ? nullptr : +[](void *ptr) noexcept {
            std::destroy_at(static_cast<Type *>(ptr));
        },
        (trivial_copy || is_pinned) ? nullptr : +[](void *dst, void *src) noexcept {
            auto &d = *static_cast<Type *>(dst);
            auto &s = *static_cast<Type *>(src);
            d = stl::move(s);
            std::destroy_at(stl::addressof(s));
        },
        (trivial_copy || is_pinned) ? nullptr : +[](void *dst, void *src) noexcept {
            auto &s = *static_cast<Type *>(src);
            ::new(dst) Type(stl::move(s));
            std::destroy_at(stl::addressof(s));
        },
        (trivial_copy || is_pinned) ? nullptr : +[](void *lhs, void *rhs) noexcept {
            using stl::swap;
            swap(*static_cast<Type *>(lhs), *static_cast<Type *>(rhs));
        },
        trivial_init ? nullptr : +[](void *dst, const void *src) -> bool {
            if(src != nullptr) {
                if constexpr(stl::is_copy_constructible_v<Type>) {
                    ::new(dst) Type(*static_cast<const Type *>(src));
                    return true;
                } else {
                    return false;
                }
            } else {
                if constexpr(stl::is_default_constructible_v<Type>) {
                    ::new(dst) Type();
                    return true;
                } else {
                    return false;
                }
            }
        }};
    return desc;
}

template<typename Type, auto Page>
class raw_storage_iterator final {
    template<typename, auto>
    friend class raw_storage_iterator;

public:
    using value_type = stl::remove_const_t<Type>;
    using pointer = Type *;
    using reference = Type &;
    using difference_type = stl::ptrdiff_t;
    using iterator_category = stl::random_access_iterator_tag;

    constexpr raw_storage_iterator() noexcept = default;

    constexpr raw_storage_iterator(void *const *ref, const difference_type idx) noexcept
        : pages{ref},
          offset{idx} {}

    template<stl::same_as<stl::remove_const_t<Type>> Other>
    requires stl::is_const_v<Type>
    constexpr raw_storage_iterator(const raw_storage_iterator<Other, Page> &other) noexcept
        : raw_storage_iterator{other.pages, other.offset} {}

    constexpr raw_storage_iterator &operator++() noexcept {
        return --offset, *this;
    }

    constexpr raw_storage_iterator operator++(int) noexcept {
        const raw_storage_iterator orig = *this;
        return ++(*this), orig;
    }

    constexpr raw_storage_iterator &operator--() noexcept {
        return ++offset, *this;
    }

    constexpr raw_storage_iterator operator--(int) noexcept {
        const raw_storage_iterator orig = *this;
        return operator--(), orig;
    }

    constexpr raw_storage_iterator &operator+=(const difference_type value) noexcept {
        offset -= value;
        return *this;
    }

    constexpr raw_storage_iterator operator+(const difference_type value) const noexcept {
        raw_storage_iterator copy = *this;
        return (copy += value);
    }

    constexpr raw_storage_iterator &operator-=(const difference_type value) noexcept {
        return (*this += -value);
    }

    constexpr raw_storage_iterator operator-(const difference_type value) const noexcept {
        return (*this + -value);
    }

    [[nodiscard]] constexpr reference operator[](const difference_type value) const noexcept {
        const auto pos = static_cast<stl::size_t>(index() - value);
        return static_cast<pointer>(pages[pos / Page])[fast_mod(pos, Page)];
    }

    [[nodiscard]] constexpr pointer operator->() const noexcept {
        return stl::addressof(operator[](0));
    }

    [[nodiscard]] constexpr reference operator*() const noexcept {
        return operator[](0);
    }

    template<typename Other, auto Arg>
    [[nodiscard]] constexpr stl::ptrdiff_t operator-(const raw_storage_iterator<Other, Arg> &other) const noexcept {
        return other.offset - offset;
    }

    template<typename Other, auto Arg>
    [[nodiscard]] constexpr bool operator==(const raw_storage_iterator<Other, Arg> &other) const noexcept {
        return offset == other.offset;
    }

    template<typename Other, auto Arg>
    [[nodiscard]] constexpr auto operator<=>(const raw_storage_iterator<Other, Arg> &other) const noexcept {
        return other.offset <=> offset;
    }

    [[nodiscard]] constexpr difference_type index() const noexcept {
        return offset - 1;
    }

private:
    void *const *pages{nullptr};
    difference_type offset{};
};

template<typename Entity>
class raw_paged_storage: public basic_sparse_set<Entity, stl::allocator<Entity>> {
    using base_type = basic_sparse_set<Entity, stl::allocator<Entity>>;
    using underlying_iterator = base_type::basic_iterator;

    [[nodiscard]] static void *alloc_page(const stl::size_t bytes, const stl::size_t align) {
        if(align > __STDCPP_DEFAULT_NEW_ALIGNMENT__) {
            return ::operator new(bytes, std::align_val_t{align});
        }
        return ::operator new(bytes);
    }

    static void free_page(void *ptr, const stl::size_t align) noexcept {
        if(align > __STDCPP_DEFAULT_NEW_ALIGNMENT__) {
            ::operator delete(ptr, std::align_val_t{align});
        } else {
            ::operator delete(ptr);
        }
    }

    static void raw_swap_bytes(void *lhs, void *rhs, stl::size_t n) noexcept {
        auto *a = static_cast<unsigned char *>(lhs);
        auto *b = static_cast<unsigned char *>(rhs);
        unsigned char buf[64];
        while(n > 0u) {
            const stl::size_t chunk = (n < sizeof(buf)) ? n : sizeof(buf);
            std::memcpy(buf, a, chunk);
            std::memcpy(a, b, chunk);
            std::memcpy(b, buf, chunk);
            a += chunk;
            b += chunk;
            n -= chunk;
        }
    }

    void grow_page_table(const stl::size_t needed) {
        if(needed <= page_cap) {
            return;
        }
        stl::size_t new_cap = (page_cap == 0u) ? 4u : page_cap * 2u;
        while(new_cap < needed) {
            new_cap *= 2u;
        }
        auto **new_pages = static_cast<void **>(::operator new(new_cap * sizeof(void *)));
        if(page_count > 0u) {
            std::memcpy(new_pages, pages, page_count * sizeof(void *));
        }
        ::operator delete(pages);
        pages = new_pages;
        page_cap = new_cap;
    }

    [[nodiscard]] void *raw_element_at(const stl::size_t pos) const noexcept {
        const auto page_idx = pos / desc->page_size;
        const auto elem_idx = pos & (desc->page_size - 1u);
        return static_cast<unsigned char *>(pages[page_idx]) + elem_idx * desc->elem_size;
    }

    void pop_one_no_signal(const Entity entt) {
        const auto pos = base_type::index(entt);
        void *elem = raw_element_at(pos);

        if(desc->policy == deletion_policy::in_place) {
            base_type::in_place_pop(entt);
            if(desc->destroy_one != nullptr) {
                desc->destroy_one(elem);
            }
        } else {
            const auto last_pos = base_type::size() - 1u;
            void *other = raw_element_at(last_pos);
            base_type::swap_and_pop(entt);
            if(pos == last_pos) {
                if(desc->destroy_one != nullptr) {
                    desc->destroy_one(elem);
                }
            } else if(desc->move_assign_and_destroy != nullptr) {
                desc->move_assign_and_destroy(elem, other);
            } else {
                std::memcpy(elem, other, desc->elem_size);
            }
        }
    }

    [[nodiscard]] const void *get_at(const stl::size_t pos) const final {
        return raw_element_at(pos);
    }

    void swap_or_move(const stl::size_t from, const stl::size_t to) final {
        ENTT_ASSERT((from + 1u) && !desc->is_pinned, "Pinned type");
        if(desc->is_pinned) {
            return;
        }
        if(desc->policy == deletion_policy::in_place && base_type::operator[](to) == tombstone) {
            void *src = raw_element_at(from);
            void *dst = assure_raw_at(to);
            if(desc->move_construct_and_destroy != nullptr) {
                desc->move_construct_and_destroy(dst, src);
            } else {
                std::memcpy(dst, src, desc->elem_size);
            }
        } else {
            void *lhs = raw_element_at(from);
            void *rhs = raw_element_at(to);
            if(desc->swap_elements != nullptr) {
                desc->swap_elements(lhs, rhs);
            } else {
                raw_swap_bytes(lhs, rhs, desc->elem_size);
            }
        }
    }

protected:
    void *assure_raw_at(const stl::size_t pos) {
        const auto idx = pos / desc->page_size;
        if(!(idx < page_count)) {
            grow_page_table(idx + 1u);
            const stl::size_t page_bytes = desc->page_size * desc->elem_size;
            for(stl::size_t curr = page_count; curr <= idx; ++curr) {
                pages[curr] = alloc_page(page_bytes, desc->elem_align);
                page_count = curr + 1u;
            }
        }
        const auto elem_idx = pos & (desc->page_size - 1u);
        return static_cast<unsigned char *>(pages[idx]) + elem_idx * desc->elem_size;
    }

    void shrink_to_size(const stl::size_t sz) {
        const auto from = (sz + desc->page_size - 1u) / desc->page_size;

        if(desc->destroy_one != nullptr) {
            for(stl::size_t pos = sz, length = base_type::size(); pos < length; ++pos) {
                if(desc->policy != deletion_policy::in_place || base_type::data()[pos] != tombstone) {
                    desc->destroy_one(raw_element_at(pos));
                }
            }
        }

        for(stl::size_t pos = from; pos < page_count; ++pos) {
            free_page(pages[pos], desc->elem_align);
        }
        page_count = from;

        if(from == 0u) {
            ::operator delete(pages);
            pages = nullptr;
            page_cap = 0u;
        } else if(from < page_cap) {
            auto **new_pages = static_cast<void **>(::operator new(from * sizeof(void *)));
            std::memcpy(new_pages, pages, from * sizeof(void *));
            ::operator delete(pages);
            pages = new_pages;
            page_cap = from;
        }
    }

    void pop(underlying_iterator first, underlying_iterator last) final {
        if(base_type::has_destruction_signals()) {
            for(; first != last; ++first) {
                const auto entt = *first;
                base_type::publish_destroy(entt);
                if(base_type::contains(entt)) {
                    pop_one_no_signal(entt);
                }
            }
        } else {
            for(; first != last; ++first) {
                pop_one_no_signal(*first);
            }
        }
    }

    void pop_all() final {
        if(base_type::has_destruction_signals()) {
            for(auto entt: static_cast<base_type &>(*this)) {
                if(desc->policy != deletion_policy::in_place || entt != tombstone) {
                    base_type::publish_destroy(entt);
                }
            }
        }

        if(desc->destroy_one == nullptr) {
            base_type::pop_all_no_signal();
        } else {
            for(auto first = base_type::begin(); !(first.index() < 0); ++first) {
                if(desc->policy == deletion_policy::in_place) {
                    if(*first != tombstone) {
                        const auto idx = static_cast<stl::size_t>(first.index());
                        base_type::in_place_pop(*first);
                        desc->destroy_one(raw_element_at(idx));
                    }
                } else {
                    const auto idx = static_cast<stl::size_t>(first.index());
                    base_type::swap_and_pop(*first);
                    desc->destroy_one(raw_element_at(idx));
                }
            }
        }
    }

    underlying_iterator try_emplace(const Entity entt, const bool force_back, const void *value) final {
        if(desc->trivial_value_init) {
            const auto it = base_type::try_emplace_entity(entt, force_back);
            void *elem = assure_raw_at(static_cast<stl::size_t>(it.index()));
            if(value != nullptr) {
                std::memcpy(elem, value, desc->elem_size);
            } else {
                std::memset(elem, 0, desc->elem_size);
            }
            base_type::publish_construct(*it);
            return it;
        }

        const auto it = base_type::try_emplace_entity(entt, force_back);
        void *elem = assure_raw_at(static_cast<stl::size_t>(it.index()));
        if(!desc->try_emplace_raw(elem, value)) {
            base_type::pop_no_signal(it, it + 1u);
            return base_type::end();
        }
        base_type::publish_construct(*it);
        return it;
    }

    raw_paged_storage(const type_info &info, const raw_storage_descriptor &descriptor, const stl::allocator<Entity> &allocator)
        : base_type{info, descriptor.policy, allocator},
          desc{&descriptor} {}

    raw_paged_storage(raw_paged_storage &&other) noexcept
        : base_type{static_cast<base_type &&>(other)},
          pages{stl::exchange(other.pages, nullptr)},
          page_count{stl::exchange(other.page_count, 0u)},
          page_cap{stl::exchange(other.page_cap, 0u)},
          desc{other.desc} {}

    raw_paged_storage(raw_paged_storage &&other, const stl::allocator<Entity> &allocator)
        : base_type{static_cast<base_type &&>(other), allocator},
          pages{stl::exchange(other.pages, nullptr)},
          page_count{stl::exchange(other.page_count, 0u)},
          page_cap{stl::exchange(other.page_cap, 0u)},
          desc{other.desc} {}

    void swap(raw_paged_storage &other) noexcept {
        using stl::swap;
        swap(pages, other.pages);
        swap(page_count, other.page_count);
        swap(page_cap, other.page_cap);
        swap(desc, other.desc);
        base_type::swap(other);
    }

public:
    ~raw_paged_storage() override {
        shrink_to_size(0u);
    }

    void reserve(const stl::size_t cap) final {
        if(cap != 0u) {
            base_type::reserve(cap);
            assure_raw_at(cap - 1u);
        }
    }

    [[nodiscard]] stl::size_t capacity() const noexcept final {
        return page_count * desc->page_size;
    }

    void shrink_to_fit() final {
        base_type::shrink_to_fit();
        shrink_to_size(base_type::size());
    }

protected:
    void **pages{nullptr};
    stl::size_t page_count{0u};
    stl::size_t page_cap{0u};
    const raw_storage_descriptor *desc;
};

} // namespace internal
/*! @endcond */

/**
 * @brief Storage implementation.
 *
 * Internal data structures arrange elements to maximize performance. There are
 * no guarantees that objects are returned in the insertion order when iterate
 * a storage. Do not make assumption on the order in any case.
 *
 * @warning
 * Empty types aren't explicitly instantiated. Therefore, many of the functions
 * normally available for non-empty types will not be available for empty ones.
 *
 * @tparam Type Element type.
 * @tparam Entity A valid entity type.
 * @tparam Allocator Type of allocator used to manage memory and elements.
 */
template<typename Type, typename Entity, typename Allocator>
class basic_storage: public basic_sparse_set<Entity, typename stl::allocator_traits<Allocator>::template rebind_alloc<Entity>> {
    using alloc_traits = stl::allocator_traits<Allocator>;
    static_assert(stl::is_same_v<typename alloc_traits::value_type, Type>, "Invalid value type");
    using container_type = stl::vector<typename alloc_traits::pointer, typename alloc_traits::template rebind_alloc<typename alloc_traits::pointer>>;
    using underlying_type = basic_sparse_set<Entity, typename alloc_traits::template rebind_alloc<Entity>>;
    using underlying_iterator = underlying_type::basic_iterator;
    using traits_type = component_traits<Type, Entity>;

    [[nodiscard]] auto &element_at(const stl::size_t pos) const {
        return payload[pos / traits_type::page_size][fast_mod(pos, traits_type::page_size)];
    }

    auto assure_at_least(const stl::size_t pos) {
        const auto idx = pos / traits_type::page_size;

        if(!(idx < payload.size())) {
            auto curr = payload.size();
            allocator_type allocator{get_allocator()};
            payload.resize(idx + 1u, nullptr);

            ENTT_TRY {
                for(const auto last = payload.size(); curr < last; ++curr) {
                    payload[curr] = alloc_traits::allocate(allocator, traits_type::page_size);
                }
            }
            ENTT_CATCH {
                payload.resize(curr);
                ENTT_THROW;
            }
        }

        return payload[idx] + fast_mod(pos, traits_type::page_size);
    }

    template<typename... Args>
    auto emplace_element(const Entity entt, const bool force_back, Args &&...args) {
        const auto it = base_type::try_emplace_entity(entt, force_back);

        ENTT_TRY {
            auto *elem = stl::to_address(assure_at_least(static_cast<size_type>(it.index())));
            entt::uninitialized_construct_using_allocator(elem, get_allocator(), stl::forward<Args>(args)...);
        }
        ENTT_CATCH {
            base_type::pop_no_signal(it, it + 1u);
            ENTT_THROW;
        }

        return it;
    }

    void shrink_to_size(const stl::size_t sz) {
        const auto from = (sz + traits_type::page_size - 1u) / traits_type::page_size;
        allocator_type allocator{get_allocator()};

        if constexpr(!stl::is_trivially_destructible_v<element_type>) {
            for(auto pos = sz, length = base_type::size(); pos < length; ++pos) {
                if constexpr(traits_type::in_place_delete) {
                    if(base_type::data()[pos] != tombstone) {
                        alloc_traits::destroy(allocator, stl::addressof(element_at(pos)));
                    }
                } else {
                    alloc_traits::destroy(allocator, stl::addressof(element_at(pos)));
                }
            }
        }

        for(auto pos = from, last = payload.size(); pos < last; ++pos) {
            alloc_traits::deallocate(allocator, payload[pos], traits_type::page_size);
        }

        payload.resize(from);
        payload.shrink_to_fit();
    }

    void swap_at(const stl::size_t lhs, const stl::size_t rhs) {
        using stl::swap;
        swap(element_at(lhs), element_at(rhs));
    }

    void move_to(const stl::size_t lhs, const stl::size_t rhs) {
        auto &elem = element_at(lhs);
        allocator_type allocator{get_allocator()};
        entt::uninitialized_construct_using_allocator(stl::to_address(assure_at_least(rhs)), allocator, stl::move(elem));
        alloc_traits::destroy(allocator, stl::addressof(elem));
    }

private:
    [[nodiscard]] const void *get_at(const stl::size_t pos) const final {
        return stl::addressof(element_at(pos));
    }

    void swap_or_move([[maybe_unused]] const stl::size_t from, [[maybe_unused]] const stl::size_t to) override {
        static constexpr bool is_pinned_type = !(stl::is_move_constructible_v<Type> && stl::is_move_assignable_v<Type>);
        // use a runtime value to avoid compile-time suppression that drives the code coverage tool crazy
        ENTT_ASSERT((from + 1u) && !is_pinned_type, "Pinned type");

        if constexpr(!is_pinned_type) {
            if constexpr(traits_type::in_place_delete) {
                (base_type::operator[](to) == tombstone) ? move_to(from, to) : swap_at(from, to);
            } else {
                swap_at(from, to);
            }
        }
    }

protected:
    /**
     * @brief Erases entities from a storage.
     * @param first An iterator to the first element of the range of entities.
     * @param last An iterator past the last element of the range of entities.
     */
    void pop(underlying_iterator first, underlying_iterator last) override {
        for(allocator_type allocator{get_allocator()}; first != last; ++first) {
            // cannot use first.index() because it would break with cross iterators
            auto &elem = element_at(base_type::index(*first));

            if constexpr(traits_type::in_place_delete) {
                base_type::in_place_pop(*first);
                alloc_traits::destroy(allocator, stl::addressof(elem));
            } else if constexpr(stl::is_trivially_destructible_v<element_type>) {
                elem = stl::move(element_at(base_type::size() - 1u));
                base_type::swap_and_pop(*first);
            } else {
                auto &other = element_at(base_type::size() - 1u);
                // destroying on exit allows reentrant destructors
                [[maybe_unused]] auto unused = stl::exchange(elem, stl::move(other));
                alloc_traits::destroy(allocator, stl::addressof(other));
                base_type::swap_and_pop(*first);
            }
        }
    }

    /*! @brief Erases all entities of a storage. */
    void pop_all() override {
        if constexpr(stl::is_trivially_destructible_v<element_type>) {
            base_type::pop_all();
        } else {
            allocator_type allocator{get_allocator()};

            for(auto first = base_type::begin(); !(first.index() < 0); ++first) {
                if constexpr(traits_type::in_place_delete) {
                    if(*first != tombstone) {
                        base_type::in_place_pop(*first);
                        alloc_traits::destroy(allocator, stl::addressof(element_at(static_cast<size_type>(first.index()))));
                    }
                } else {
                    base_type::swap_and_pop(*first);
                    alloc_traits::destroy(allocator, stl::addressof(element_at(static_cast<size_type>(first.index()))));
                }
            }
        }
    }

    /**
     * @brief Assigns an entity to a storage.
     * @param entt A valid identifier.
     * @param value Optional opaque value.
     * @param force_back Force back insertion.
     * @return Iterator pointing to the emplaced element.
     */
    underlying_iterator try_emplace([[maybe_unused]] const Entity entt, [[maybe_unused]] const bool force_back, const void *value) override {
        if(value != nullptr) {
            if constexpr(stl::is_copy_constructible_v<element_type>) {
                return emplace_element(entt, force_back, *static_cast<const element_type *>(value));
            } else {
                return base_type::end();
            }
        } else {
            if constexpr(stl::is_default_constructible_v<element_type>) {
                return emplace_element(entt, force_back);
            } else {
                return base_type::end();
            }
        }
    }

public:
    /*! @brief Allocator type. */
    using allocator_type = Allocator;
    /*! @brief Base type. */
    using base_type = underlying_type;
    /*! @brief Element type. */
    using element_type = Type;
    /*! @brief Type of the objects assigned to entities. */
    using value_type = element_type;
    /*! @brief Underlying entity identifier. */
    using entity_type = Entity;
    /*! @brief Unsigned integer type. */
    using size_type = stl::size_t;
    /*! @brief Signed integer type. */
    using difference_type = stl::ptrdiff_t;
    /*! @brief Pointer type to contained elements. */
    using pointer = container_type::pointer;
    /*! @brief Constant pointer type to contained elements. */
    using const_pointer = alloc_traits::template rebind_traits<typename alloc_traits::const_pointer>::const_pointer;
    /*! @brief Random access iterator type. */
    using iterator = internal::storage_iterator<container_type, traits_type::page_size>;
    /*! @brief Constant random access iterator type. */
    using const_iterator = internal::storage_iterator<const container_type, traits_type::page_size>;
    /*! @brief Reverse iterator type. */
    using reverse_iterator = stl::reverse_iterator<iterator>;
    /*! @brief Constant reverse iterator type. */
    using const_reverse_iterator = stl::reverse_iterator<const_iterator>;
    /*! @brief Extended iterable storage proxy. */
    using iterable = iterable_adaptor<internal::extended_storage_iterator<typename base_type::iterator, iterator>>;
    /*! @brief Constant extended iterable storage proxy. */
    using const_iterable = iterable_adaptor<internal::extended_storage_iterator<typename base_type::const_iterator, const_iterator>>;
    /*! @brief Extended reverse iterable storage proxy. */
    using reverse_iterable = iterable_adaptor<internal::extended_storage_iterator<typename base_type::reverse_iterator, reverse_iterator>>;
    /*! @brief Constant extended reverse iterable storage proxy. */
    using const_reverse_iterable = iterable_adaptor<internal::extended_storage_iterator<typename base_type::const_reverse_iterator, const_reverse_iterator>>;
    /*! @brief Storage deletion policy. */
    static constexpr deletion_policy storage_policy{traits_type::in_place_delete};

    /*! @brief Default constructor. */
    basic_storage()
        : basic_storage{allocator_type{}} {}

    /**
     * @brief Constructs an empty storage with a given allocator.
     * @param allocator The allocator to use.
     */
    explicit basic_storage(const allocator_type &allocator)
        : base_type{type_id<element_type>(), storage_policy, allocator},
          payload{allocator} {}

    /*! @brief Default copy constructor, deleted on purpose. */
    basic_storage(const basic_storage &) = delete;

    /**
     * @brief Move constructor.
     * @param other The instance to move from.
     */
    basic_storage(basic_storage &&other) noexcept
        : base_type{static_cast<base_type &&>(other)},
          payload{stl::move(other.payload)} {}

    /**
     * @brief Allocator-extended move constructor.
     * @param other The instance to move from.
     * @param allocator The allocator to use.
     */
    basic_storage(basic_storage &&other, const allocator_type &allocator)
        : base_type{static_cast<base_type &&>(other), allocator},
          payload{stl::move(other.payload), allocator} {
        ENTT_ASSERT(alloc_traits::is_always_equal::value || get_allocator() == other.get_allocator(), "Copying a storage is not allowed");
    }

    /*! @brief Default destructor. */
    // NOLINTNEXTLINE(bugprone-exception-escape)
    ~basic_storage() override {
        shrink_to_size(0u);
    }

    /**
     * @brief Default copy assignment operator, deleted on purpose.
     * @return This storage.
     */
    basic_storage &operator=(const basic_storage &) = delete;

    /**
     * @brief Move assignment operator.
     * @param other The instance to move from.
     * @return This storage.
     */
    basic_storage &operator=(basic_storage &&other) noexcept {
        ENTT_ASSERT(alloc_traits::is_always_equal::value || get_allocator() == other.get_allocator(), "Copying a storage is not allowed");
        swap(other);
        return *this;
    }

    /**
     * @brief Exchanges the contents with those of a given storage.
     * @param other Storage to exchange the content with.
     */
    void swap(basic_storage &other) noexcept {
        using stl::swap;
        swap(payload, other.payload);
        base_type::swap(other);
    }

    /**
     * @brief Returns the associated allocator.
     * @return The associated allocator.
     */
    [[nodiscard]] constexpr allocator_type get_allocator() const noexcept {
        return payload.get_allocator();
    }

    /**
     * @brief Increases the capacity of a storage.
     *
     * If the new capacity is greater than the current capacity, new storage is
     * allocated, otherwise the method does nothing.
     *
     * @param cap Desired capacity.
     */
    void reserve(const size_type cap) override {
        if(cap != 0u) {
            base_type::reserve(cap);
            assure_at_least(cap - 1u);
        }
    }

    /**
     * @brief Returns the number of elements that a storage has currently
     * allocated space for.
     * @return Capacity of the storage.
     */
    [[nodiscard]] size_type capacity() const noexcept override {
        return payload.size() * traits_type::page_size;
    }

    /*! @brief Requests the removal of unused capacity. */
    void shrink_to_fit() override {
        base_type::shrink_to_fit();
        shrink_to_size(base_type::size());
    }

    /**
     * @brief Direct access to the array of objects.
     * @return A pointer to the array of objects.
     */
    [[nodiscard]] const_pointer raw() const noexcept {
        return payload.data();
    }

    /*! @copydoc raw */
    [[nodiscard]] pointer raw() noexcept {
        return payload.data();
    }

    /**
     * @brief Returns an iterator to the beginning.
     *
     * If the storage is empty, the returned iterator will be equal to `end()`.
     *
     * @return An iterator to the first instance of the internal array.
     */
    [[nodiscard]] const_iterator cbegin() const noexcept {
        const auto pos = static_cast<difference_type>(base_type::size());
        return const_iterator{&payload, pos};
    }

    /*! @copydoc cbegin */
    [[nodiscard]] const_iterator begin() const noexcept {
        return cbegin();
    }

    /*! @copydoc begin */
    [[nodiscard]] iterator begin() noexcept {
        const auto pos = static_cast<difference_type>(base_type::size());
        return iterator{&payload, pos};
    }

    /**
     * @brief Returns an iterator to the end.
     * @return An iterator to the element following the last instance of the
     * internal array.
     */
    [[nodiscard]] const_iterator cend() const noexcept {
        return const_iterator{&payload, {}};
    }

    /*! @copydoc cend */
    [[nodiscard]] const_iterator end() const noexcept {
        return cend();
    }

    /*! @copydoc end */
    [[nodiscard]] iterator end() noexcept {
        return iterator{&payload, {}};
    }

    /**
     * @brief Returns a reverse iterator to the beginning.
     *
     * If the storage is empty, the returned iterator will be equal to `rend()`.
     *
     * @return An iterator to the first instance of the reversed internal array.
     */
    [[nodiscard]] const_reverse_iterator crbegin() const noexcept {
        return stl::make_reverse_iterator(cend());
    }

    /*! @copydoc crbegin */
    [[nodiscard]] const_reverse_iterator rbegin() const noexcept {
        return crbegin();
    }

    /*! @copydoc rbegin */
    [[nodiscard]] reverse_iterator rbegin() noexcept {
        return stl::make_reverse_iterator(end());
    }

    /**
     * @brief Returns a reverse iterator to the end.
     * @return An iterator to the element following the last instance of the
     * reversed internal array.
     */
    [[nodiscard]] const_reverse_iterator crend() const noexcept {
        return stl::make_reverse_iterator(cbegin());
    }

    /*! @copydoc crend */
    [[nodiscard]] const_reverse_iterator rend() const noexcept {
        return crend();
    }

    /*! @copydoc rend */
    [[nodiscard]] reverse_iterator rend() noexcept {
        return stl::make_reverse_iterator(begin());
    }

    /**
     * @brief Returns the object assigned to an entity.
     *
     * @warning
     * Attempting to use an entity that doesn't belong to the storage results in
     * undefined behavior.
     *
     * @param entt A valid identifier.
     * @return The object assigned to the entity.
     */
    [[nodiscard]] const value_type &get(const entity_type entt) const noexcept {
        return element_at(base_type::index(entt));
    }

    /*! @copydoc get */
    [[nodiscard]] value_type &get(const entity_type entt) noexcept {
        return const_cast<value_type &>(stl::as_const(*this).get(entt));
    }

    /**
     * @brief Returns the object assigned to an entity as a tuple.
     * @param entt A valid identifier.
     * @return The object assigned to the entity as a tuple.
     */
    [[nodiscard]] stl::tuple<const value_type &> get_as_tuple(const entity_type entt) const noexcept {
        return stl::forward_as_tuple(get(entt));
    }

    /*! @copydoc get_as_tuple */
    [[nodiscard]] stl::tuple<value_type &> get_as_tuple(const entity_type entt) noexcept {
        return stl::forward_as_tuple(get(entt));
    }

    /**
     * @brief Assigns an entity to a storage and constructs its object.
     *
     * @warning
     * Attempting to use an entity that already belongs to the storage results
     * in undefined behavior.
     *
     * @tparam Args Types of arguments to use to construct the object.
     * @param entt A valid identifier.
     * @param args Parameters to use to construct an object for the entity.
     * @return A reference to the newly created object.
     */
    template<typename... Args>
    value_type &emplace(const entity_type entt, Args &&...args) {
        if constexpr(stl::is_aggregate_v<value_type> && (sizeof...(Args) != 0u || !stl::is_default_constructible_v<value_type>)) {
            const auto it = emplace_element(entt, false, Type{stl::forward<Args>(args)...});
            return element_at(static_cast<size_type>(it.index()));
        } else {
            const auto it = emplace_element(entt, false, stl::forward<Args>(args)...);
            return element_at(static_cast<size_type>(it.index()));
        }
    }

    /**
     * @brief Updates the instance assigned to a given entity in-place.
     * @tparam Func Types of the function objects to invoke.
     * @param entt A valid identifier.
     * @param func Valid function objects.
     * @return A reference to the updated instance.
     */
    template<typename... Func>
    value_type &patch(const entity_type entt, Func &&...func) {
        const auto idx = base_type::index(entt);
        auto &elem = element_at(idx);
        (stl::forward<Func>(func)(elem), ...);
        return elem;
    }

    /**
     * @brief Assigns one or more entities to a storage and constructs their
     * objects from a given instance.
     *
     * @warning
     * Attempting to assign an entity that already belongs to the storage
     * results in undefined behavior.
     *
     * @param first An iterator to the first element of the range of entities.
     * @param last An iterator past the last element of the range of entities.
     * @param value An instance of the object to construct.
     * @return Iterator pointing to the first element inserted, if any.
     */
    iterator insert(stl::input_iterator auto first, stl::input_iterator auto last, const value_type &value = {}) {
        for(; first != last; ++first) {
            emplace_element(*first, true, value);
        }

        return begin();
    }

    /**
     * @brief Assigns one or more entities to a storage and constructs their
     * objects from a given range.
     *
     * @sa construct
     *
     * @tparam It Type of input iterator.
     * @param first An iterator to the first element of the range of entities.
     * @param last An iterator past the last element of the range of entities.
     * @param from An iterator to the first element of the range of objects.
     * @return Iterator pointing to the first element inserted, if any.
     */
    template<stl::input_iterator It>
    requires stl::same_as<typename stl::iterator_traits<It>::value_type, value_type>
    iterator insert(stl::input_iterator auto first, stl::input_iterator auto last, It from) {
        for(; first != last; ++first, ++from) {
            emplace_element(*first, true, *from);
        }

        return begin();
    }

    /**
     * @brief Returns an iterable object to use to _visit_ a storage.
     *
     * The iterable object returns a tuple that contains the current entity and
     * a reference to its element.
     *
     * @return An iterable object to use to _visit_ the storage.
     */
    [[nodiscard]] iterable each() noexcept {
        return iterable{{base_type::begin(), begin()}, {base_type::end(), end()}};
    }

    /*! @copydoc each */
    [[nodiscard]] const_iterable each() const noexcept {
        return const_iterable{{base_type::cbegin(), cbegin()}, {base_type::cend(), cend()}};
    }

    /**
     * @brief Returns a reverse iterable object to use to _visit_ a storage.
     *
     * @sa each
     *
     * @return A reverse iterable object to use to _visit_ the storage.
     */
    [[nodiscard]] reverse_iterable reach() noexcept {
        return reverse_iterable{{base_type::rbegin(), rbegin()}, {base_type::rend(), rend()}};
    }

    /*! @copydoc reach */
    [[nodiscard]] const_reverse_iterable reach() const noexcept {
        return const_reverse_iterable{{base_type::crbegin(), crbegin()}, {base_type::crend(), crend()}};
    }

private:
    container_type payload;
};

template<typename Type, typename Entity>
requires (component_traits<Type, Entity>::page_size != 0u && !stl::is_same_v<Type, Entity>)
class basic_storage<Type, Entity, stl::allocator<Type>>
    : public internal::raw_paged_storage<Entity> {
    using raw_base_type = internal::raw_paged_storage<Entity>;
    using underlying_type = basic_sparse_set<Entity, stl::allocator<Entity>>;
    using traits_type = component_traits<Type, Entity>;

    [[nodiscard]] Type &element_at(const stl::size_t pos) const noexcept {
        return static_cast<Type *>(this->pages[pos / traits_type::page_size])[fast_mod(pos, traits_type::page_size)];
    }

    template<typename... Args>
    auto emplace_element(const Entity entt, const bool force_back, Args &&...args) {
        const auto it = base_type::try_emplace_entity(entt, force_back);

        ENTT_TRY {
            void *elem = this->assure_raw_at(static_cast<size_type>(it.index()));
            ::new(elem) Type(stl::forward<Args>(args)...);
        }
        ENTT_CATCH {
            base_type::pop_no_signal(it, it + 1u);
            ENTT_THROW;
        }

        return it;
    }

public:
    /*! @brief Allocator type. */
    using allocator_type = stl::allocator<Type>;
    /*! @brief Base type. */
    using base_type = underlying_type;
    /*! @brief Element type. */
    using element_type = Type;
    /*! @brief Type of the objects assigned to entities. */
    using value_type = element_type;
    /*! @brief Underlying entity identifier. */
    using entity_type = Entity;
    /*! @brief Unsigned integer type. */
    using size_type = stl::size_t;
    /*! @brief Signed integer type. */
    using difference_type = stl::ptrdiff_t;
    /*! @brief Pointer type to contained elements. */
    using pointer = Type **;
    /*! @brief Constant pointer type to contained elements. */
    using const_pointer = const Type *const *;
    /*! @brief Random access iterator type. */
    using iterator = internal::raw_storage_iterator<Type, traits_type::page_size>;
    /*! @brief Constant random access iterator type. */
    using const_iterator = internal::raw_storage_iterator<const Type, traits_type::page_size>;
    /*! @brief Reverse iterator type. */
    using reverse_iterator = stl::reverse_iterator<iterator>;
    /*! @brief Constant reverse iterator type. */
    using const_reverse_iterator = stl::reverse_iterator<const_iterator>;
    /*! @brief Extended iterable storage proxy. */
    using iterable = iterable_adaptor<internal::extended_storage_iterator<typename base_type::iterator, iterator>>;
    /*! @brief Constant extended iterable storage proxy. */
    using const_iterable = iterable_adaptor<internal::extended_storage_iterator<typename base_type::const_iterator, const_iterator>>;
    /*! @brief Extended reverse iterable storage proxy. */
    using reverse_iterable = iterable_adaptor<internal::extended_storage_iterator<typename base_type::reverse_iterator, reverse_iterator>>;
    /*! @brief Constant extended reverse iterable storage proxy. */
    using const_reverse_iterable = iterable_adaptor<internal::extended_storage_iterator<typename base_type::const_reverse_iterator, const_reverse_iterator>>;
    /*! @brief Storage deletion policy. */
    static constexpr deletion_policy storage_policy{traits_type::in_place_delete};

    /*! @brief Default constructor. */
    basic_storage()
        : basic_storage{allocator_type{}} {}

    /*! @brief Constructs an empty storage with a given allocator. */
    explicit basic_storage(const allocator_type &allocator)
        : raw_base_type{type_id<element_type>(), internal::storage_descriptor_for<Type, Entity>(), stl::allocator<Entity>{allocator}} {}

    /*! @brief Default copy constructor, deleted on purpose. */
    basic_storage(const basic_storage &) = delete;

    /*! @brief Move constructor. */
    basic_storage(basic_storage &&other) noexcept = default;

    /*! @brief Allocator-extended move constructor. */
    basic_storage(basic_storage &&other, const allocator_type &allocator)
        : raw_base_type{static_cast<raw_base_type &&>(other), stl::allocator<Entity>{allocator}} {}

    /*! @brief Default destructor. */
    ~basic_storage() override = default;

    /*! @brief Default copy assignment operator, deleted on purpose. */
    basic_storage &operator=(const basic_storage &) = delete;

    /*! @brief Move assignment operator. */
    basic_storage &operator=(basic_storage &&other) noexcept {
        swap(other);
        return *this;
    }

    /*! @brief Exchanges the contents with those of a given storage. */
    void swap(basic_storage &other) noexcept {
        raw_base_type::swap(other);
    }

    /*! @brief Returns the associated allocator. */
    [[nodiscard]] constexpr allocator_type get_allocator() const noexcept {
        return allocator_type{};
    }

    /*! @brief Direct access to the array of objects. */
    [[nodiscard]] const_pointer raw() const noexcept {
        return reinterpret_cast<const_pointer>(this->pages);
    }

    /*! @copydoc raw */
    [[nodiscard]] pointer raw() noexcept {
        return reinterpret_cast<pointer>(this->pages);
    }

    [[nodiscard]] const_iterator cbegin() const noexcept {
        const auto pos = static_cast<difference_type>(base_type::size());
        return const_iterator{this->pages, pos};
    }

    [[nodiscard]] const_iterator begin() const noexcept {
        return cbegin();
    }

    [[nodiscard]] iterator begin() noexcept {
        const auto pos = static_cast<difference_type>(base_type::size());
        return iterator{this->pages, pos};
    }

    [[nodiscard]] const_iterator cend() const noexcept {
        return const_iterator{this->pages, {}};
    }

    [[nodiscard]] const_iterator end() const noexcept {
        return cend();
    }

    [[nodiscard]] iterator end() noexcept {
        return iterator{this->pages, {}};
    }

    [[nodiscard]] const_reverse_iterator crbegin() const noexcept {
        return stl::make_reverse_iterator(cend());
    }

    [[nodiscard]] const_reverse_iterator rbegin() const noexcept {
        return crbegin();
    }

    [[nodiscard]] reverse_iterator rbegin() noexcept {
        return stl::make_reverse_iterator(end());
    }

    [[nodiscard]] const_reverse_iterator crend() const noexcept {
        return stl::make_reverse_iterator(cbegin());
    }

    [[nodiscard]] const_reverse_iterator rend() const noexcept {
        return crend();
    }

    [[nodiscard]] reverse_iterator rend() noexcept {
        return stl::make_reverse_iterator(begin());
    }

    [[nodiscard]] const value_type &get(const entity_type entt) const noexcept {
        return element_at(base_type::index(entt));
    }

    [[nodiscard]] value_type &get(const entity_type entt) noexcept {
        return const_cast<value_type &>(stl::as_const(*this).get(entt));
    }

    [[nodiscard]] stl::tuple<const value_type &> get_as_tuple(const entity_type entt) const noexcept {
        return stl::forward_as_tuple(get(entt));
    }

    [[nodiscard]] stl::tuple<value_type &> get_as_tuple(const entity_type entt) noexcept {
        return stl::forward_as_tuple(get(entt));
    }

    template<typename... Args>
    value_type &emplace(const entity_type entt, Args &&...args) {
        if constexpr(stl::is_aggregate_v<value_type> && (sizeof...(Args) != 0u || !stl::is_default_constructible_v<value_type>)) {
            const auto it = emplace_element(entt, false, Type{stl::forward<Args>(args)...});
            return element_at(static_cast<size_type>(it.index()));
        } else {
            const auto it = emplace_element(entt, false, stl::forward<Args>(args)...);
            return element_at(static_cast<size_type>(it.index()));
        }
    }

    template<typename... Func>
    value_type &patch(const entity_type entt, Func &&...func) {
        const auto idx = base_type::index(entt);
        auto &elem = element_at(idx);
        (stl::forward<Func>(func)(elem), ...);
        return elem;
    }

    iterator insert(stl::input_iterator auto first, stl::input_iterator auto last, const value_type &value = {}) {
        for(; first != last; ++first) {
            emplace_element(*first, true, value);
        }

        return begin();
    }

    template<stl::input_iterator It>
    requires stl::same_as<typename stl::iterator_traits<It>::value_type, value_type>
    iterator insert(stl::input_iterator auto first, stl::input_iterator auto last, It from) {
        for(; first != last; ++first, ++from) {
            emplace_element(*first, true, *from);
        }

        return begin();
    }

    [[nodiscard]] iterable each() noexcept {
        return iterable{{base_type::begin(), begin()}, {base_type::end(), end()}};
    }

    [[nodiscard]] const_iterable each() const noexcept {
        return const_iterable{{base_type::cbegin(), cbegin()}, {base_type::cend(), cend()}};
    }

    [[nodiscard]] reverse_iterable reach() noexcept {
        return reverse_iterable{{base_type::rbegin(), rbegin()}, {base_type::rend(), rend()}};
    }

    [[nodiscard]] const_reverse_iterable reach() const noexcept {
        return const_reverse_iterable{{base_type::crbegin(), crbegin()}, {base_type::crend(), crend()}};
    }
};

/*! @copydoc basic_storage */
template<typename Type, typename Entity, typename Allocator>
requires (component_traits<Type, Entity>::page_size == 0u)
class basic_storage<Type, Entity, Allocator>
    : public basic_sparse_set<Entity, typename stl::allocator_traits<Allocator>::template rebind_alloc<Entity>> {
    using alloc_traits = stl::allocator_traits<Allocator>;
    static_assert(stl::is_same_v<typename alloc_traits::value_type, Type>, "Invalid value type");
    using traits_type = component_traits<Type, Entity>;

public:
    /*! @brief Allocator type. */
    using allocator_type = Allocator;
    /*! @brief Base type. */
    using base_type = basic_sparse_set<Entity, typename alloc_traits::template rebind_alloc<Entity>>;
    /*! @brief Element type. */
    using element_type = Type;
    /*! @brief Type of the objects assigned to entities. */
    using value_type = void;
    /*! @brief Underlying entity identifier. */
    using entity_type = Entity;
    /*! @brief Unsigned integer type. */
    using size_type = stl::size_t;
    /*! @brief Signed integer type. */
    using difference_type = stl::ptrdiff_t;
    /*! @brief Extended iterable storage proxy. */
    using iterable = iterable_adaptor<internal::extended_storage_iterator<typename base_type::iterator>>;
    /*! @brief Constant extended iterable storage proxy. */
    using const_iterable = iterable_adaptor<internal::extended_storage_iterator<typename base_type::const_iterator>>;
    /*! @brief Extended reverse iterable storage proxy. */
    using reverse_iterable = iterable_adaptor<internal::extended_storage_iterator<typename base_type::reverse_iterator>>;
    /*! @brief Constant extended reverse iterable storage proxy. */
    using const_reverse_iterable = iterable_adaptor<internal::extended_storage_iterator<typename base_type::const_reverse_iterator>>;
    /*! @brief Storage deletion policy. */
    static constexpr deletion_policy storage_policy{traits_type::in_place_delete};

    /*! @brief Default constructor. */
    basic_storage()
        : basic_storage{allocator_type{}} {}

    /**
     * @brief Constructs an empty container with a given allocator.
     * @param allocator The allocator to use.
     */
    explicit basic_storage(const allocator_type &allocator)
        : base_type{type_id<element_type>(), storage_policy, allocator} {}

    /*! @brief Default copy constructor, deleted on purpose. */
    basic_storage(const basic_storage &) = delete;

    /**
     * @brief Move constructor.
     * @param other The instance to move from.
     */
    basic_storage(basic_storage &&other) noexcept = default;

    /**
     * @brief Allocator-extended move constructor.
     * @param other The instance to move from.
     * @param allocator The allocator to use.
     */
    basic_storage(basic_storage &&other, const allocator_type &allocator)
        : base_type{stl::move(other), allocator} {}

    /*! @brief Default destructor. */
    ~basic_storage() override = default;

    /**
     * @brief Default copy assignment operator, deleted on purpose.
     * @return This storage.
     */
    basic_storage &operator=(const basic_storage &) = delete;

    /**
     * @brief Move assignment operator.
     * @param other The instance to move from.
     * @return This storage.
     */
    basic_storage &operator=(basic_storage &&other) noexcept = default;

    /**
     * @brief Returns the associated allocator.
     * @return The associated allocator.
     */
    [[nodiscard]] constexpr allocator_type get_allocator() const noexcept {
        return allocator_type{base_type::get_allocator()};
    }

    /**
     * @brief Returns the object assigned to an entity, that is `void`.
     *
     * @warning
     * Attempting to use an entity that doesn't belong to the storage results in
     * undefined behavior.
     *
     * @param entt A valid identifier.
     */
    void get([[maybe_unused]] const entity_type entt) const noexcept {
        ENTT_ASSERT(base_type::contains(entt), "Invalid entity");
    }

    /**
     * @brief Returns an empty tuple.
     * @param entt A valid identifier.
     * @return Returns an empty tuple.
     */
    [[nodiscard]] stl::tuple<> get_as_tuple([[maybe_unused]] const entity_type entt) const noexcept {
        ENTT_ASSERT(base_type::contains(entt), "Invalid entity");
        return stl::tuple{};
    }

    /**
     * @brief Assigns an entity to a storage and constructs its object.
     *
     * @warning
     * Attempting to use an entity that already belongs to the storage results
     * in undefined behavior.
     *
     * @param entt A valid identifier.
     */
    void emplace(const entity_type entt, const auto &...) {
        base_type::try_emplace_entity(entt, false);
    }

    /**
     * @brief Updates the instance assigned to a given entity in-place.
     * @tparam Func Types of the function objects to invoke.
     * @param entt A valid identifier.
     * @param func Valid function objects.
     */
    template<typename... Func>
    void patch([[maybe_unused]] const entity_type entt, Func &&...func) {
        ENTT_ASSERT(base_type::contains(entt), "Invalid entity");
        (stl::forward<Func>(func)(), ...);
    }

    /**
     * @brief Assigns entities to a storage.
     * @param first An iterator to the first element of the range of entities.
     * @param last An iterator past the last element of the range of entities.
     */
    void insert(stl::input_iterator auto first, stl::input_iterator auto last, const auto &...) {
        for(; first != last; ++first) {
            base_type::try_emplace_entity(*first, true);
        }
    }

    /**
     * @brief Returns an iterable object to use to _visit_ a storage.
     *
     * The iterable object returns a tuple that contains the current entity.
     *
     * @return An iterable object to use to _visit_ the storage.
     */
    [[nodiscard]] iterable each() noexcept {
        return iterable{base_type::begin(), base_type::end()};
    }

    /*! @copydoc each */
    [[nodiscard]] const_iterable each() const noexcept {
        return const_iterable{base_type::cbegin(), base_type::cend()};
    }

    /**
     * @brief Returns a reverse iterable object to use to _visit_ a storage.
     *
     * @sa each
     *
     * @return A reverse iterable object to use to _visit_ the storage.
     */
    [[nodiscard]] reverse_iterable reach() noexcept {
        return reverse_iterable{{base_type::rbegin()}, {base_type::rend()}};
    }

    /*! @copydoc reach */
    [[nodiscard]] const_reverse_iterable reach() const noexcept {
        return const_reverse_iterable{{base_type::crbegin()}, {base_type::crend()}};
    }
};

/**
 * @brief Swap-only entity storage specialization.
 * @tparam Entity A valid entity type.
 * @tparam Allocator Type of allocator used to manage memory and elements.
 */
template<typename Entity, typename Allocator>
class basic_storage<Entity, Entity, Allocator>
    : public basic_sparse_set<Entity, Allocator> {
    using alloc_traits = stl::allocator_traits<Allocator>;
    static_assert(stl::is_same_v<typename alloc_traits::value_type, Entity>, "Invalid value type");
    using underlying_iterator = basic_sparse_set<Entity, Allocator>::basic_iterator;
    using traits_type = entt_traits<Entity>;

    auto from_placeholder() noexcept {
        const auto entt = traits_type::combine(static_cast<traits_type::entity_type>(placeholder), {});
        ENTT_ASSERT(entt != null, "No more entities available");
        placeholder += static_cast<size_type>(entt != null);
        return entt;
    }

    auto next() noexcept {
        entity_type entt = from_placeholder();

        while(base_type::current(entt) != traits_type::to_version(tombstone) && entt != null) {
            entt = from_placeholder();
        }

        return entt;
    }

protected:
    /*! @brief Erases all entities of a storage. */
    void pop_all() override {
        base_type::pop_all();
        placeholder = {};
    }

    /**
     * @brief Assigns an entity to a storage.
     * @param hint A valid identifier.
     * @return Iterator pointing to the emplaced element.
     */
    underlying_iterator try_emplace(const Entity hint, const bool, const void *) override {
        const auto entt = generate(hint);
        base_type::publish_construct(entt);
        return base_type::find(entt);
    }

public:
    /*! @brief Allocator type. */
    using allocator_type = Allocator;
    /*! @brief Base type. */
    using base_type = basic_sparse_set<Entity, Allocator>;
    /*! @brief Element type. */
    using element_type = Entity;
    /*! @brief Type of the objects assigned to entities. */
    using value_type = void;
    /*! @brief Underlying entity identifier. */
    using entity_type = Entity;
    /*! @brief Unsigned integer type. */
    using size_type = stl::size_t;
    /*! @brief Signed integer type. */
    using difference_type = stl::ptrdiff_t;
    /*! @brief Extended iterable storage proxy. */
    using iterable = iterable_adaptor<internal::extended_storage_iterator<typename base_type::iterator>>;
    /*! @brief Constant extended iterable storage proxy. */
    using const_iterable = iterable_adaptor<internal::extended_storage_iterator<typename base_type::const_iterator>>;
    /*! @brief Extended reverse iterable storage proxy. */
    using reverse_iterable = iterable_adaptor<internal::extended_storage_iterator<typename base_type::reverse_iterator>>;
    /*! @brief Constant extended reverse iterable storage proxy. */
    using const_reverse_iterable = iterable_adaptor<internal::extended_storage_iterator<typename base_type::const_reverse_iterator>>;
    /*! @brief Storage deletion policy. */
    static constexpr deletion_policy storage_policy = deletion_policy::swap_only;

    /*! @brief Default constructor. */
    basic_storage()
        : basic_storage{allocator_type{}} {
    }

    /**
     * @brief Constructs an empty container with a given allocator.
     * @param allocator The allocator to use.
     */
    explicit basic_storage(const allocator_type &allocator)
        : base_type{type_id<void>(), storage_policy, allocator} {}

    /*! @brief Default copy constructor, deleted on purpose. */
    basic_storage(const basic_storage &) = delete;

    /**
     * @brief Move constructor.
     * @param other The instance to move from.
     */
    // NOLINTNEXTLINE(cppcoreguidelines-rvalue-reference-param-not-moved)
    basic_storage(basic_storage &&other) noexcept
        : base_type{static_cast<base_type &&>(other)},
          placeholder{other.placeholder} {}

    /**
     * @brief Allocator-extended move constructor.
     * @param other The instance to move from.
     * @param allocator The allocator to use.
     */
    // NOLINTNEXTLINE(cppcoreguidelines-rvalue-reference-param-not-moved)
    basic_storage(basic_storage &&other, const allocator_type &allocator)
        : base_type{static_cast<base_type &&>(other), allocator},
          placeholder{other.placeholder} {}

    /*! @brief Default destructor. */
    ~basic_storage() override = default;

    /**
     * @brief Default copy assignment operator, deleted on purpose.
     * @return This storage.
     */
    basic_storage &operator=(const basic_storage &) = delete;

    /**
     * @brief Move assignment operator.
     * @param other The instance to move from.
     * @return This storage.
     */
    basic_storage &operator=(basic_storage &&other) noexcept {
        placeholder = other.placeholder;
        base_type::operator=(stl::move(other));
        return *this;
    }

    /**
     * @brief Exchanges the contents with those of a given storage.
     * @param other Storage to exchange the content with.
     */
    void swap(basic_storage &other) noexcept {
        using stl::swap;
        swap(placeholder, other.placeholder);
        base_type::swap(other);
    }

    /**
     * @brief Returns the object assigned to an entity, that is `void`.
     *
     * @warning
     * Attempting to use an entity that doesn't belong to the storage results in
     * undefined behavior.
     *
     * @param entt A valid identifier.
     */
    void get([[maybe_unused]] const entity_type entt) const noexcept {
        ENTT_ASSERT(base_type::index(entt) < base_type::free_list(), "The requested entity is not a live one");
    }

    /**
     * @brief Returns an empty tuple.
     * @param entt A valid identifier.
     * @return Returns an empty tuple.
     */
    [[nodiscard]] stl::tuple<> get_as_tuple([[maybe_unused]] const entity_type entt) const noexcept {
        ENTT_ASSERT(base_type::index(entt) < base_type::free_list(), "The requested entity is not a live one");
        return stl::tuple{};
    }

    /**
     * @brief Creates a new identifier or recycles a destroyed one.
     * @return A valid identifier.
     */
    entity_type generate() {
        const auto len = base_type::free_list();
        const auto entt = (len == base_type::size()) ? next() : base_type::data()[len];
        return *base_type::try_emplace(entt, true);
    }

    /**
     * @brief Creates a new identifier or recycles a destroyed one.
     *
     * If the requested identifier isn't in use, the suggested one is used.
     * Otherwise, a new identifier is returned.
     *
     * @param hint Required identifier.
     * @return A valid identifier.
     */
    entity_type generate(const entity_type hint) {
        if(hint != null && hint != tombstone) {
            if(const auto curr = traits_type::construct(traits_type::to_entity(hint), base_type::current(hint)); curr == tombstone || !(base_type::index(curr) < base_type::free_list())) {
                return *base_type::try_emplace(hint, true);
            }
        }

        return generate();
    }

    /**
     * @brief Assigns each element in a range an identifier.
     * @tparam It Type of output iterator.
     * @param first An iterator to the first element of the range to generate.
     * @param last An iterator past the last element of the range to generate.
     */
    template<stl::output_iterator<entity_type> It>
    void generate(It first, It last) {
        for(const auto sz = base_type::size(); first != last && base_type::free_list() != sz; ++first) {
            *first = *base_type::try_emplace(base_type::data()[base_type::free_list()], true);
        }

        for(; first != last; ++first) {
            *first = *base_type::try_emplace(next(), true);
        }
    }

    /**
     * @brief Updates a given identifier.
     * @tparam Func Types of the function objects to invoke.
     * @param entt A valid identifier.
     * @param func Valid function objects.
     */
    template<typename... Func>
    void patch([[maybe_unused]] const entity_type entt, Func &&...func) {
        ENTT_ASSERT(base_type::index(entt) < base_type::free_list(), "The requested entity is not a live one");
        (stl::forward<Func>(func)(), ...);
    }

    /**
     * @brief Returns an iterable object to use to _visit_ a storage.
     *
     * The iterable object returns a tuple that contains the current entity.
     *
     * @return An iterable object to use to _visit_ the storage.
     */
    [[nodiscard]] iterable each() noexcept {
        return stl::as_const(*this).each();
    }

    /*! @copydoc each */
    [[nodiscard]] const_iterable each() const noexcept {
        const auto it = base_type::cend();
        const auto offset = static_cast<difference_type>(base_type::free_list());
        return const_iterable{it - offset, it};
    }

    /**
     * @brief Returns a reverse iterable object to use to _visit_ a storage.
     *
     * @sa each
     *
     * @return A reverse iterable object to use to _visit_ the storage.
     */
    [[nodiscard]] reverse_iterable reach() noexcept {
        return stl::as_const(*this).reach();
    }

    /*! @copydoc reach */
    [[nodiscard]] const_reverse_iterable reach() const noexcept {
        const auto it = base_type::crbegin();
        const auto offset = static_cast<difference_type>(base_type::free_list());
        return const_reverse_iterable{it, it + offset};
    }

    /**
     * @brief Sets the starting identifier for generation.
     *
     * The version is ignored, regardless of the value.
     *
     * @param hint A valid identifier.
     */
    void start_from(const entity_type hint) {
        placeholder = static_cast<size_type>(traits_type::to_entity(hint));
    }

private:
    size_type placeholder{};
};

} // namespace entt

#endif

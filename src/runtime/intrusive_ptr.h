#ifndef SKI_INTRUSIVE_PTR_H
#define SKI_INTRUSIVE_PTR_H

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace ski {

/*
 * Intrusive reference count for immutable/shared payloads.  The count lives in
 * the payload object, so no separate shared_ptr control block is allocated.
 * Operations stay atomic because list/dict/string payloads can be shared
 * between threads through messages.
 */
template <typename Derived>
class intrusive_ref_counted {
protected:
    intrusive_ref_counted() noexcept = default;
    ~intrusive_ref_counted() = default;

public:
    intrusive_ref_counted(const intrusive_ref_counted &) = delete;
    intrusive_ref_counted &operator=(const intrusive_ref_counted &) = delete;

    void ref_retain() const noexcept {
#if defined(_MSC_VER) && !defined(__clang__)
        ref_count_.fetch_add(1, std::memory_order_relaxed);
#else
        __atomic_fetch_add(&ref_count_, 1u, __ATOMIC_RELAXED);
#endif
    }

    void ref_release() const noexcept {
#if defined(_MSC_VER) && !defined(__clang__)
        if (ref_count_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
#else
        if (__atomic_fetch_sub(&ref_count_, 1u, __ATOMIC_ACQ_REL) == 1) {
#endif
            delete const_cast<Derived *>(static_cast<const Derived *>(this));
        }
    }

    std::uint32_t ref_count() const noexcept {
#if defined(_MSC_VER) && !defined(__clang__)
        return ref_count_.load(std::memory_order_relaxed);
#else
        return __atomic_load_n(&ref_count_, __ATOMIC_RELAXED);
#endif
    }

private:
#if defined(_MSC_VER) && !defined(__clang__)
    mutable std::atomic<std::uint32_t> ref_count_{1};
#else
    mutable std::uint32_t ref_count_{1};
#endif
};

/* Owning handle for intrusive_ref_counted payloads. */
template <typename T>
class intrusive_ptr {
public:
    struct adopt_tag {};

    intrusive_ptr() noexcept = default;
    intrusive_ptr(std::nullptr_t) noexcept {}
    /* Adopt a freshly allocated payload whose initial count is already 1. */
    intrusive_ptr(T *ptr, adopt_tag) noexcept : ptr_(ptr) {}

    /* Take an additional owning reference to an existing payload. */
    static intrusive_ptr<T> retain(T *ptr) noexcept {
        if (ptr)
            ptr->ref_retain();
        return intrusive_ptr<T>(ptr, adopt_tag{});
    }

    intrusive_ptr(const intrusive_ptr &other) noexcept : ptr_(other.ptr_) {
        if (ptr_)
            ptr_->ref_retain();
    }

    intrusive_ptr(intrusive_ptr &&other) noexcept : ptr_(other.ptr_) {
        other.ptr_ = nullptr;
    }

    ~intrusive_ptr() { reset(); }

    intrusive_ptr &operator=(const intrusive_ptr &other) noexcept {
        if (this != &other) {
            if (other.ptr_)
                other.ptr_->ref_retain();
            reset();
            ptr_ = other.ptr_;
        }
        return *this;
    }

    intrusive_ptr &operator=(intrusive_ptr &&other) noexcept {
        if (this != &other) {
            reset();
            ptr_ = other.ptr_;
            other.ptr_ = nullptr;
        }
        return *this;
    }

    intrusive_ptr &operator=(std::nullptr_t) noexcept {
        reset();
        return *this;
    }

    void reset() noexcept {
        if (!ptr_)
            return;
        T *old = ptr_;
        ptr_ = nullptr;
        old->ref_release();
    }

    void swap(intrusive_ptr &other) noexcept { std::swap(ptr_, other.ptr_); }

    T *get() const noexcept { return ptr_; }
    T *operator->() const noexcept { return ptr_; }
    T &operator*() const noexcept { return *ptr_; }
    explicit operator bool() const noexcept { return ptr_ != nullptr; }
    std::uint32_t use_count() const noexcept {
        return ptr_ ? ptr_->ref_count() : 0;
    }

private:
    T *ptr_ = nullptr;
};

template <typename T, typename... Args>
intrusive_ptr<T> make_intrusive(Args &&...args) {
    return intrusive_ptr<T>(new T(std::forward<Args>(args)...),
                            typename intrusive_ptr<T>::adopt_tag{});
}

template <typename T>
inline bool operator==(const intrusive_ptr<T> &left,
                       const intrusive_ptr<T> &right) noexcept {
    return left.get() == right.get();
}

template <typename T>
inline bool operator!=(const intrusive_ptr<T> &left,
                       const intrusive_ptr<T> &right) noexcept {
    return left.get() != right.get();
}

template <typename T>
inline bool operator==(const intrusive_ptr<T> &left, std::nullptr_t) noexcept {
    return left.get() == nullptr;
}

template <typename T>
inline bool operator==(std::nullptr_t, const intrusive_ptr<T> &right) noexcept {
    return right.get() == nullptr;
}

template <typename T>
inline bool operator!=(const intrusive_ptr<T> &left, std::nullptr_t) noexcept {
    return left.get() != nullptr;
}

template <typename T>
inline bool operator!=(std::nullptr_t, const intrusive_ptr<T> &right) noexcept {
    return right.get() != nullptr;
}

template <typename T>
inline bool operator==(const intrusive_ptr<T> &left, const T *right) noexcept {
    return left.get() == right;
}

template <typename T>
inline bool operator==(const T *left, const intrusive_ptr<T> &right) noexcept {
    return left == right.get();
}

template <typename T>
inline bool operator!=(const intrusive_ptr<T> &left, const T *right) noexcept {
    return left.get() != right;
}

template <typename T>
inline bool operator!=(const T *left, const intrusive_ptr<T> &right) noexcept {
    return left != right.get();
}

} // namespace ski

#endif

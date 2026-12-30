#ifndef SYCL_FASTTREE_SYCL_SORT_HPP
#define SYCL_FASTTREE_SYCL_SORT_HPP

/**
 * @file sycl_sort.hpp
 * @brief Self-contained SYCL sorting primitives for `fasttree` (`sort_keys`, `sort_by_key`).
 *
 * Overview:
 *   Decouples `hlbvh.hpp`, `domain_decomposition.hpp`, and `voronex::alg` from direct
 *   `oneapi::dpl` calls so code compiles cleanly on both Intel DPC++ (`icpx`) and
 *   AdaptiveCpp (`acpp`).
 *   - Under Intel DPC++: on NVIDIA CUDA (`ext_oneapi_cuda`), dispatches supported
 *     arithmetic keys and multi-word `fasttree::sfc_key` structs to CUDA CUB's
 *     8-bit OneSweep `DeviceRadixSort` via weak `extern "C"` hooks (linked from
 *     `libvoronex_cuda_sort.so`). Falls back cleanly on CPU/Intel/AMD/standalone builds
 *     to `oneapi::dpl::sort` / `sort_by_key` / `stable_sort_by_key` (and LSD word-by-word
 *     `oneapi::dpl::stable_sort_by_key` passes for multi-word `sfc_key` to stay on the
 *     radix-sort path and avoid `oneDPL`'s NVPTX merge-sort deadlock on `sm_80`).
 *   - Under AdaptiveCpp: dispatches integral keys to `cub::DeviceRadixSort` on CUDA or
 *     `rocprim::radix_sort_*` on ROCm/HIP when available; otherwise executes a portable,
 *     stable SYCL 8-bit LSD radix sort (histogram -> `hipsycl::algorithms::exclusive_scan`
 *     -> scatter) on both CPU (`omp.accelerated`) and GPU, supporting integral keys and
 *     multi-word `fasttree::sfc_key` structs (including 128-bit emulated words).
 */

#include <sycl/sycl.hpp>

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>

#if !defined(__ACPP__) && !defined(__HIPSYCL__)
#include <oneapi/dpl/algorithm>
#include <oneapi/dpl/execution>
#else
#include <hipSYCL/algorithms/algorithm.hpp>
#include <hipSYCL/algorithms/numeric.hpp>
#include <hipSYCL/algorithms/util/allocation_cache.hpp>
#include <algorithm>
#include <functional>
#include <limits>

#if defined(__ACPP_ENABLE_CUDA_TARGET__) && __has_include(<cub/device/device_radix_sort.cuh>)
#include <cub/device/device_radix_sort.cuh>
#define FASTTREE_ACPP_HAS_CUB 1
#endif

#if defined(__ACPP_ENABLE_HIP_TARGET__) && __has_include(<rocprim/device/device_radix_sort.hpp>)
#include <rocprim/device/device_radix_sort.hpp>
#define FASTTREE_ACPP_HAS_ROCPRIM 1
#endif
#endif

namespace fasttree::alg {

namespace detail {

template <typename T>
concept HasLoHiWord = requires(const T &w) {
    { w.lo } -> std::convertible_to<uint64_t>;
    { w.hi } -> std::convertible_to<uint64_t>;
};

template <typename T>
concept MultiWordSfcKey = requires(const T &k) {
    k.hs;
    k.is;
    k.ls;
};

} // namespace detail

#if !defined(__ACPP__) && !defined(__HIPSYCL__)

#if defined(SYCL_EXT_ONEAPI_BACKEND_CUDA) && !defined(__SYCL_DEVICE_ONLY__) &&                     \
    (defined(__GNUC__) || defined(__clang__))
#define FASTTREE_DPCPP_HAS_CUDA_CUB_HOOK 1
extern "C" {
__attribute__((weak)) int
fasttree_cuda_cub_sort_pairs_i32_u64(int dev_id, int32_t *keys, uint64_t *vals, size_t n);
__attribute__((weak)) int
fasttree_cuda_cub_sort_pairs_u32_u64(int dev_id, uint32_t *keys, uint64_t *vals, size_t n);
__attribute__((weak)) int
fasttree_cuda_cub_sort_pairs_u64_i32(int dev_id, uint64_t *keys, int32_t *vals, size_t n);
__attribute__((weak)) int
fasttree_cuda_cub_sort_pairs_u64_f64(int dev_id, uint64_t *keys, double *vals, size_t n);
__attribute__((weak)) int
fasttree_cuda_cub_sort_pairs_u64_u64(int dev_id, uint64_t *keys, uint64_t *vals, size_t n);
__attribute__((weak)) int
fasttree_cuda_cub_sort_pairs_i64_f64(int dev_id, int64_t *keys, double *vals, size_t n);
__attribute__((weak)) int fasttree_cuda_cub_sort_pairs_sfc64_u64(
    int dev_id, void *keys, uint64_t *vals, size_t n, int end_bit
);
__attribute__((weak)) int fasttree_cuda_cub_sort_pairs_sfc64_f64(
    int dev_id, void *keys, double *vals, size_t n, int end_bit
);
__attribute__((weak)) int fasttree_cuda_cub_sort_pairs_sfc64_i32(
    int dev_id, void *keys, int32_t *vals, size_t n, int end_bit
);
__attribute__((weak)) int fasttree_cuda_cub_sort_pairs_sfc32_u64(
    int dev_id, void *keys, uint64_t *vals, size_t n, int end_bit
);
__attribute__((weak)) int fasttree_cuda_cub_sort_keys_u64(int dev_id, uint64_t *keys, size_t n);
__attribute__((weak)) int
fasttree_cuda_cub_sort_keys_sfc64(int dev_id, void *keys, size_t n, int end_bit);
__attribute__((weak)) int
fasttree_cuda_cub_sort_keys_sfc32(int dev_id, void *keys, size_t n, int end_bit);
} // extern "C"
#endif

namespace detail {

inline void check_cub_rc(int rc, const char *op) {
    if (rc != 0) {
        throw std::runtime_error(
            std::string("CUB DeviceRadixSort failed in ") + op + " (cudaError=" +
            std::to_string(rc) + ")"
        );
    }
}

template <typename KeyT, typename ValT>
inline bool try_dpcpp_cuda_cub_sort_pairs(sycl::queue &q, KeyT *keys, ValT *vals, size_t n) {
#if defined(FASTTREE_DPCPP_HAS_CUDA_CUB_HOOK)
    if (q.get_backend() != sycl::backend::ext_oneapi_cuda) return false;
    const int dev_id =
        static_cast<int>(sycl::get_native<sycl::backend::ext_oneapi_cuda>(q.get_device()));

    // Defense-in-depth: never hand raw pageable host pointers (std::vector::data()) to CUB.
    const bool k_host = (sycl::get_pointer_type(keys, q.get_context()) == sycl::usm::alloc::unknown);
    const bool v_host = (sycl::get_pointer_type(vals, q.get_context()) == sycl::usm::alloc::unknown);
    KeyT      *d_keys = keys;
    ValT      *d_vals = vals;
    if (k_host || v_host) {
        q.wait();
        if (k_host) {
            d_keys = sycl::malloc_device<KeyT>(n, q);
            q.copy(keys, d_keys, n);
        }
        if (v_host) {
            d_vals = sycl::malloc_device<ValT>(n, q);
            q.copy(vals, d_vals, n);
        }
        q.wait();
    }
    auto finish = [&](bool ok) {
        if (k_host) {
            if (ok) q.copy(d_keys, keys, n).wait();
            sycl::free(d_keys, q);
        }
        if (v_host) {
            if (ok) q.copy(d_vals, vals, n).wait();
            sycl::free(d_vals, q);
        }
        return ok;
    };

    if constexpr (std::is_integral_v<KeyT> && std::is_signed_v<KeyT> && sizeof(KeyT) == 4 &&
                  std::is_integral_v<ValT> && std::is_unsigned_v<ValT> && sizeof(ValT) == 8) {
        if (fasttree_cuda_cub_sort_pairs_i32_u64) {
            q.wait();
            check_cub_rc(
                fasttree_cuda_cub_sort_pairs_i32_u64(
                    dev_id, reinterpret_cast<int32_t *>(d_keys), reinterpret_cast<uint64_t *>(d_vals), n
                ),
                "pairs_i32_u64"
            );
            return finish(true);
        }
    } else if constexpr (std::is_integral_v<KeyT> && std::is_unsigned_v<KeyT> && sizeof(KeyT) == 4 &&
                         std::is_integral_v<ValT> && std::is_unsigned_v<ValT> &&
                         sizeof(ValT) == 8) {
        if (fasttree_cuda_cub_sort_pairs_u32_u64) {
            q.wait();
            check_cub_rc(
                fasttree_cuda_cub_sort_pairs_u32_u64(
                    dev_id,
                    reinterpret_cast<uint32_t *>(d_keys),
                    reinterpret_cast<uint64_t *>(d_vals),
                    n
                ),
                "pairs_u32_u64"
            );
            return finish(true);
        }
    } else if constexpr (std::is_integral_v<KeyT> && std::is_unsigned_v<KeyT> && sizeof(KeyT) == 8 &&
                         std::is_integral_v<ValT> && std::is_signed_v<ValT> && sizeof(ValT) == 4) {
        if (fasttree_cuda_cub_sort_pairs_u64_i32) {
            q.wait();
            check_cub_rc(
                fasttree_cuda_cub_sort_pairs_u64_i32(
                    dev_id, reinterpret_cast<uint64_t *>(d_keys), reinterpret_cast<int32_t *>(d_vals), n
                ),
                "pairs_u64_i32"
            );
            return finish(true);
        }
    } else if constexpr (std::is_integral_v<KeyT> && std::is_unsigned_v<KeyT> && sizeof(KeyT) == 8 &&
                         std::is_same_v<ValT, double>) {
        if (fasttree_cuda_cub_sort_pairs_u64_f64) {
            q.wait();
            check_cub_rc(
                fasttree_cuda_cub_sort_pairs_u64_f64(
                    dev_id, reinterpret_cast<uint64_t *>(d_keys), d_vals, n
                ),
                "pairs_u64_f64"
            );
            return finish(true);
        }
    } else if constexpr (std::is_integral_v<KeyT> && std::is_unsigned_v<KeyT> && sizeof(KeyT) == 8 &&
                         std::is_integral_v<ValT> && std::is_unsigned_v<ValT> &&
                         sizeof(ValT) == 8) {
        if (fasttree_cuda_cub_sort_pairs_u64_u64) {
            q.wait();
            check_cub_rc(
                fasttree_cuda_cub_sort_pairs_u64_u64(
                    dev_id,
                    reinterpret_cast<uint64_t *>(d_keys),
                    reinterpret_cast<uint64_t *>(d_vals),
                    n
                ),
                "pairs_u64_u64"
            );
            return finish(true);
        }
    } else if constexpr (std::is_integral_v<KeyT> && std::is_signed_v<KeyT> && sizeof(KeyT) == 8 &&
                         std::is_same_v<ValT, double>) {
        if (fasttree_cuda_cub_sort_pairs_i64_f64) {
            q.wait();
            check_cub_rc(
                fasttree_cuda_cub_sort_pairs_i64_f64(
                    dev_id, reinterpret_cast<int64_t *>(d_keys), d_vals, n
                ),
                "pairs_i64_f64"
            );
            return finish(true);
        }
    } else if constexpr (MultiWordSfcKey<KeyT>) {
        using WordT = std::decay_t<decltype(std::declval<const KeyT &>().ls)>;
        if constexpr (std::is_integral_v<WordT> && std::is_unsigned_v<WordT> &&
                      sizeof(WordT) == 8 && sizeof(KeyT) == 24 && std::is_standard_layout_v<KeyT>) {
#if defined(BITS_PER_DIMENSION) && defined(POSITIONS_IN_64BIT)
            constexpr int end_bit = 3 * BITS_PER_DIMENSION;
#elif defined(POSITIONS_IN_64BIT)
            constexpr int end_bit = 126;
#else
            constexpr int end_bit = 192;
#endif
            if constexpr (std::is_integral_v<ValT> && std::is_unsigned_v<ValT> &&
                          sizeof(ValT) == 8) {
                if (fasttree_cuda_cub_sort_pairs_sfc64_u64) {
                    q.wait();
                    check_cub_rc(
                        fasttree_cuda_cub_sort_pairs_sfc64_u64(
                            dev_id, d_keys, reinterpret_cast<uint64_t *>(d_vals), n, end_bit
                        ),
                        "pairs_sfc64_u64"
                    );
                    return finish(true);
                }
            } else if constexpr (std::is_same_v<ValT, double>) {
                if (fasttree_cuda_cub_sort_pairs_sfc64_f64) {
                    q.wait();
                    check_cub_rc(
                        fasttree_cuda_cub_sort_pairs_sfc64_f64(dev_id, d_keys, d_vals, n, end_bit),
                        "pairs_sfc64_f64"
                    );
                    return finish(true);
                }
            } else if constexpr (std::is_integral_v<ValT> && std::is_signed_v<ValT> &&
                                 sizeof(ValT) == 4) {
                if (fasttree_cuda_cub_sort_pairs_sfc64_i32) {
                    q.wait();
                    check_cub_rc(
                        fasttree_cuda_cub_sort_pairs_sfc64_i32(
                            dev_id, d_keys, reinterpret_cast<int32_t *>(d_vals), n, end_bit
                        ),
                        "pairs_sfc64_i32"
                    );
                    return finish(true);
                }
            }
        } else if constexpr (std::is_integral_v<WordT> && std::is_unsigned_v<WordT> &&
                             sizeof(WordT) == 4 && sizeof(KeyT) == 12 &&
                             std::is_standard_layout_v<KeyT>) {
#if defined(BITS_PER_DIMENSION) && defined(POSITIONS_IN_32BIT)
            constexpr int end_bit = 3 * BITS_PER_DIMENSION;
#elif defined(POSITIONS_IN_32BIT)
            constexpr int end_bit = 63;
#else
            constexpr int end_bit = 96;
#endif
            if constexpr (std::is_integral_v<ValT> && std::is_unsigned_v<ValT> &&
                          sizeof(ValT) == 8) {
                if (fasttree_cuda_cub_sort_pairs_sfc32_u64) {
                    q.wait();
                    check_cub_rc(
                        fasttree_cuda_cub_sort_pairs_sfc32_u64(
                            dev_id, d_keys, reinterpret_cast<uint64_t *>(d_vals), n, end_bit
                        ),
                        "pairs_sfc32_u64"
                    );
                    return finish(true);
                }
            }
        }
    }
    return finish(false);
#else
    (void)q;
    (void)keys;
    (void)vals;
    (void)n;
    return false;
#endif
}

template <typename KeyT>
inline bool try_dpcpp_cuda_cub_sort_keys(sycl::queue &q, KeyT *keys, size_t n) {
#if defined(FASTTREE_DPCPP_HAS_CUDA_CUB_HOOK)
    if (q.get_backend() != sycl::backend::ext_oneapi_cuda) return false;
    const int dev_id =
        static_cast<int>(sycl::get_native<sycl::backend::ext_oneapi_cuda>(q.get_device()));

    const bool k_host = (sycl::get_pointer_type(keys, q.get_context()) == sycl::usm::alloc::unknown);
    KeyT      *d_keys = keys;
    if (k_host) {
        q.wait();
        d_keys = sycl::malloc_device<KeyT>(n, q);
        q.copy(keys, d_keys, n).wait();
    }
    auto finish = [&](bool ok) {
        if (k_host) {
            if (ok) q.copy(d_keys, keys, n).wait();
            sycl::free(d_keys, q);
        }
        return ok;
    };

    if constexpr (std::is_integral_v<KeyT> && std::is_unsigned_v<KeyT> && sizeof(KeyT) == 8) {
        if (fasttree_cuda_cub_sort_keys_u64) {
            q.wait();
            check_cub_rc(
                fasttree_cuda_cub_sort_keys_u64(dev_id, reinterpret_cast<uint64_t *>(d_keys), n),
                "keys_u64"
            );
            return finish(true);
        }
    } else if constexpr (MultiWordSfcKey<KeyT>) {
        using WordT = std::decay_t<decltype(std::declval<const KeyT &>().ls)>;
        if constexpr (std::is_integral_v<WordT> && std::is_unsigned_v<WordT> &&
                      sizeof(WordT) == 8 && sizeof(KeyT) == 24 && std::is_standard_layout_v<KeyT>) {
#if defined(BITS_PER_DIMENSION) && defined(POSITIONS_IN_64BIT)
            constexpr int end_bit = 3 * BITS_PER_DIMENSION;
#elif defined(POSITIONS_IN_64BIT)
            constexpr int end_bit = 126;
#else
            constexpr int end_bit = 192;
#endif
            if (fasttree_cuda_cub_sort_keys_sfc64) {
                q.wait();
                check_cub_rc(
                    fasttree_cuda_cub_sort_keys_sfc64(dev_id, d_keys, n, end_bit), "keys_sfc64"
                );
                return finish(true);
            }
        } else if constexpr (std::is_integral_v<WordT> && std::is_unsigned_v<WordT> &&
                             sizeof(WordT) == 4 && sizeof(KeyT) == 12 &&
                             std::is_standard_layout_v<KeyT>) {
#if defined(BITS_PER_DIMENSION) && defined(POSITIONS_IN_32BIT)
            constexpr int end_bit = 3 * BITS_PER_DIMENSION;
#elif defined(POSITIONS_IN_32BIT)
            constexpr int end_bit = 63;
#else
            constexpr int end_bit = 96;
#endif
            if (fasttree_cuda_cub_sort_keys_sfc32) {
                q.wait();
                check_cub_rc(
                    fasttree_cuda_cub_sort_keys_sfc32(dev_id, d_keys, n, end_bit), "keys_sfc32"
                );
                return finish(true);
            }
        }
    }
    return finish(false);
#else
    (void)q;
    (void)keys;
    (void)n;
    return false;
#endif
}

constexpr size_t align_up_bytes(size_t offset, size_t alignment = 64) noexcept {
    return (offset + alignment - 1) & ~(alignment - 1);
}

template <int Part, typename KeyT, typename RadixT>
inline RadixT extract_sfc_part(const KeyT &k) noexcept {
    using WordT = std::decay_t<decltype(k.ls)>;
    if constexpr (HasLoHiWord<WordT>) {
        if constexpr (Part == 0) return static_cast<RadixT>(k.ls.lo);
        else if constexpr (Part == 1) return static_cast<RadixT>(k.ls.hi);
        else if constexpr (Part == 2) return static_cast<RadixT>(k.is.lo);
        else if constexpr (Part == 3) return static_cast<RadixT>(k.is.hi);
        else if constexpr (Part == 4) return static_cast<RadixT>(k.hs.lo);
        else return static_cast<RadixT>(k.hs.hi);
    } else {
        if constexpr (Part == 0) return static_cast<RadixT>(k.ls);
        else if constexpr (Part == 1) return static_cast<RadixT>(k.is);
        else return static_cast<RadixT>(k.hs);
    }
}

template <typename KeyT>
inline bool sfc_hs_nonzero(const KeyT &k) noexcept {
    using WordT = std::decay_t<decltype(k.ls)>;
    if constexpr (HasLoHiWord<WordT>) {
        return (k.hs.lo != 0) || (k.hs.hi != 0);
    } else {
        return k.hs != WordT{0};
    }
}

template <int Part, typename KeyT, typename RadixT>
inline void dpcpp_sfc_radix_pass(
    sycl::queue &q, const KeyT *keys, RadixT *d_word, size_t *d_perm, size_t n
) {
    q.parallel_for(sycl::range<1>(n), [=](sycl::id<1> idx) {
        const size_t i = idx[0];
        d_word[i]      = extract_sfc_part<Part, KeyT, RadixT>(keys[d_perm[i]]);
    });
    if (!q.is_in_order()) q.wait();
    auto policy = oneapi::dpl::execution::make_device_policy(q);
    oneapi::dpl::stable_sort_by_key(policy, d_word, d_word + n, d_perm);
}

/**
 * @brief LSD word-by-word radix sort for multi-word `sfc_key` under DPC++.
 *
 * Each pass extracts a native unsigned word (`uint32_t` or `uint64_t`) into `d_word`
 * and runs `oneapi::dpl::stable_sort_by_key` on `(d_word, d_perm)`, which dispatches
 * directly to `oneDPL`'s `__parallel_radix_sort` instead of `__stable_sort_with_projection`.
 * Skips the `hs` pass(es) automatically when all `hs` words are zero (e.g. 64-bit mode).
 */
template <bool HasVals, typename KeyT, typename ValT>
inline void dpcpp_radix_sort_sfc(sycl::queue &q, KeyT *keys, ValT *vals, size_t n) {
    if (n <= 1) return;
    if (!q.is_in_order()) q.wait();

    using WordT  = std::decay_t<decltype(std::declval<const KeyT &>().ls)>;
    using RadixT = std::conditional_t<HasLoHiWord<WordT>, uint64_t, WordT>;
    static_assert(
        std::is_integral_v<RadixT> && std::is_unsigned_v<RadixT>,
        "Multi-word sfc_key words must be unsigned integral types (or {lo, hi} of uint64_t)"
    );

    const size_t off_word     = 0;
    const size_t off_perm     = align_up_bytes(off_word + n * sizeof(RadixT));
    const size_t off_keys_tmp = align_up_bytes(off_perm + n * sizeof(size_t));
    size_t       off_end      = off_keys_tmp + n * sizeof(KeyT);
    size_t       off_vals_tmp = 0;
    if constexpr (HasVals) {
        off_vals_tmp = align_up_bytes(off_end);
        off_end      = off_vals_tmp + n * sizeof(ValT);
    }
    const size_t off_has_hs = align_up_bytes(off_end);
    const size_t total_sz   = off_has_hs + sizeof(uint32_t);

    std::byte *d_slab     = sycl::malloc_device<std::byte>(total_sz, q);
    auto      *d_word     = reinterpret_cast<RadixT *>(d_slab + off_word);
    auto      *d_perm     = reinterpret_cast<size_t *>(d_slab + off_perm);
    auto      *d_keys_tmp = reinterpret_cast<KeyT *>(d_slab + off_keys_tmp);
    ValT      *d_vals_tmp = nullptr;
    if constexpr (HasVals) {
        d_vals_tmp = reinterpret_cast<ValT *>(d_slab + off_vals_tmp);
    }
    auto *d_has_hs = reinterpret_cast<uint32_t *>(d_slab + off_has_hs);

    q.memset(d_has_hs, 0, sizeof(uint32_t));
    if (!q.is_in_order()) q.wait();

    // Pass 0: initialize permutation, extract least-significant word, and detect nonzero hs.
    q.parallel_for(sycl::range<1>(n), [=](sycl::id<1> idx) {
        const size_t i = idx[0];
        d_perm[i]      = i;
        d_word[i]      = extract_sfc_part<0, KeyT, RadixT>(keys[i]);
        if (sfc_hs_nonzero(keys[i])) {
            sycl::atomic_ref<
                uint32_t,
                sycl::memory_order::relaxed,
                sycl::memory_scope::device,
                sycl::access::address_space::global_space>(*d_has_hs)
                .store(1u);
        }
    });

    uint32_t h_has_hs = 0;
    if (!q.is_in_order()) q.wait();
    q.memcpy(&h_has_hs, d_has_hs, sizeof(uint32_t)).wait();

    auto policy = oneapi::dpl::execution::make_device_policy(q);
    oneapi::dpl::stable_sort_by_key(policy, d_word, d_word + n, d_perm);

    if constexpr (HasLoHiWord<WordT>) {
        dpcpp_sfc_radix_pass<1>(q, keys, d_word, d_perm, n); // ls.hi
        dpcpp_sfc_radix_pass<2>(q, keys, d_word, d_perm, n); // is.lo
        dpcpp_sfc_radix_pass<3>(q, keys, d_word, d_perm, n); // is.hi
        if (h_has_hs != 0) {
            dpcpp_sfc_radix_pass<4>(q, keys, d_word, d_perm, n); // hs.lo
            dpcpp_sfc_radix_pass<5>(q, keys, d_word, d_perm, n); // hs.hi
        }
    } else {
        dpcpp_sfc_radix_pass<1>(q, keys, d_word, d_perm, n); // is
        if (h_has_hs != 0) {
            dpcpp_sfc_radix_pass<2>(q, keys, d_word, d_perm, n); // hs
        }
    }

    q.parallel_for(sycl::range<1>(n), [=](sycl::id<1> idx) {
        const size_t i = idx[0];
        const size_t p = d_perm[i];
        d_keys_tmp[i]  = keys[p];
        if constexpr (HasVals) d_vals_tmp[i] = vals[p];
    });
    if (!q.is_in_order()) q.wait();
    q.memcpy(keys, d_keys_tmp, n * sizeof(KeyT));
    if constexpr (HasVals) {
        q.memcpy(vals, d_vals_tmp, n * sizeof(ValT));
    }
    q.wait();
    sycl::free(d_slab, q);
}

} // namespace detail

template <typename KeyT>
inline void sort_keys(sycl::queue &q, KeyT *keys, size_t n) {
    if (n <= 1) return;
    if (detail::try_dpcpp_cuda_cub_sort_keys(q, keys, n)) return;
    if constexpr (detail::MultiWordSfcKey<KeyT>) {
        detail::dpcpp_radix_sort_sfc<false, KeyT, uint8_t>(q, keys, nullptr, n);
    } else {
        if (!q.is_in_order()) q.wait();
        auto policy = oneapi::dpl::execution::make_device_policy(q);
        oneapi::dpl::sort(policy, keys, keys + n);
    }
}

template <typename KeyT, typename ValT>
inline void sort_by_key(sycl::queue &q, KeyT *keys, ValT *vals, size_t n) {
    if (n <= 1) return;
    if (detail::try_dpcpp_cuda_cub_sort_pairs(q, keys, vals, n)) return;
    if constexpr (detail::MultiWordSfcKey<KeyT>) {
        detail::dpcpp_radix_sort_sfc<true>(q, keys, vals, n);
    } else {
        if (!q.is_in_order()) q.wait();
        auto policy = oneapi::dpl::execution::make_device_policy(q);
        oneapi::dpl::sort_by_key(policy, keys, keys + n, vals);
    }
}

template <typename KeyT, typename ValT>
inline void stable_sort_by_key(sycl::queue &q, KeyT *keys, ValT *vals, size_t n) {
    if (n <= 1) return;
    if (detail::try_dpcpp_cuda_cub_sort_pairs(q, keys, vals, n)) return;
    if constexpr (detail::MultiWordSfcKey<KeyT>) {
        detail::dpcpp_radix_sort_sfc<true>(q, keys, vals, n);
    } else {
        if (!q.is_in_order()) q.wait();
        auto policy = oneapi::dpl::execution::make_device_policy(q);
        oneapi::dpl::stable_sort_by_key(policy, keys, keys + n, vals);
    }
}

#else // AdaptiveCpp / hipSYCL backend

namespace detail {

inline hipsycl::algorithms::util::allocation_cache &acpp_sort_cache() {
    static hipsycl::algorithms::util::allocation_cache cache{
        hipsycl::algorithms::util::allocation_type::device
    };
    return cache;
}

template <typename KeyT, typename Enable = void>
struct RadixKeyTraits {
    static constexpr bool   supported  = false;
    static constexpr size_t num_passes = 0;
};

template <typename KeyT>
struct RadixKeyTraits<KeyT, std::enable_if_t<std::is_integral_v<KeyT>>> {
    static constexpr bool   supported  = true;
    static constexpr size_t num_passes = sizeof(KeyT);

    static constexpr unsigned extract_byte(const KeyT &k, size_t pass) noexcept {
        using U = std::make_unsigned_t<KeyT>;
        U u     = static_cast<U>(k);
        if constexpr (std::is_signed_v<KeyT>) {
            constexpr U sign_mask = U(1) << (sizeof(U) * 8 - 1);
            u ^= sign_mask;
        }
        return static_cast<unsigned>((u >> (pass * 8)) & U(0xFFu));
    }
};

template <typename KeyT>
struct RadixKeyTraits<KeyT, std::enable_if_t<MultiWordSfcKey<KeyT>>> {
    using WordT = std::decay_t<decltype(std::declval<const KeyT &>().ls)>;
    static constexpr bool supported =
        (std::is_integral_v<WordT> && std::is_unsigned_v<WordT>) || HasLoHiWord<WordT>;
    static constexpr size_t word_bytes = HasLoHiWord<WordT> ? size_t{16} : sizeof(WordT);
    static constexpr size_t num_passes = 3 * word_bytes;

    static constexpr unsigned extract_byte(const KeyT &k, size_t pass) noexcept {
        const size_t widx = pass / word_bytes;
        const size_t bidx = pass % word_bytes;
        const WordT &w    = (widx == 0) ? k.ls : ((widx == 1) ? k.is : k.hs);
        if constexpr (HasLoHiWord<WordT>) {
            const uint64_t part = (bidx < 8) ? static_cast<uint64_t>(w.lo)
                                             : static_cast<uint64_t>(w.hi);
            return static_cast<unsigned>((part >> ((bidx & 7u) * 8)) & 0xFFu);
        } else {
            return static_cast<unsigned>((w >> (bidx * 8)) & WordT(0xFFu));
        }
    }
};

template <bool HasVals, typename KeyT, typename ValT>
inline bool try_vendor_radix_sort(
    sycl::queue                                 &q,
    hipsycl::algorithms::util::allocation_group &scratch,
    KeyT                                        *keys,
    ValT                                        *vals,
    size_t                                       n
) {
#if defined(FASTTREE_ACPP_HAS_CUB)
    if constexpr (std::is_integral_v<KeyT>) {
        if (q.get_backend() == sycl::backend::cuda &&
            n <= static_cast<size_t>(std::numeric_limits<int>::max())) {
            const int num_items  = static_cast<int>(n);
            const int end_bit    = static_cast<int>(sizeof(KeyT) * 8);
            size_t    temp_bytes = 0;
            KeyT     *dk         = scratch.obtain<KeyT>(n);
            ValT     *dv         = HasVals ? scratch.obtain<ValT>(n) : nullptr;
            if constexpr (HasVals) {
                cub::DeviceRadixSort::SortPairs(
                    nullptr, temp_bytes, keys, dk, vals, dv, num_items, 0, end_bit
                );
            } else {
                cub::DeviceRadixSort::SortKeys(
                    nullptr, temp_bytes, keys, dk, num_items, 0, end_bit
                );
            }
            std::byte *d_tmp = scratch.obtain<std::byte>(std::max<size_t>(1, temp_bytes));
            q.submit([&](sycl::handler &h) {
                h.AdaptiveCpp_enqueue_custom_operation([=](sycl::interop_handle &ih) {
                    auto   stream = ih.get_native_queue<sycl::backend::cuda>();
                    size_t tb     = temp_bytes;
                    if constexpr (HasVals) {
                        cub::DeviceRadixSort::SortPairs(
                            d_tmp, tb, keys, dk, vals, dv, num_items, 0, end_bit, stream
                        );
                    } else {
                        cub::DeviceRadixSort::SortKeys(
                            d_tmp, tb, keys, dk, num_items, 0, end_bit, stream
                        );
                    }
                });
            });
            q.memcpy(keys, dk, n * sizeof(KeyT));
            if constexpr (HasVals) q.memcpy(vals, dv, n * sizeof(ValT));
            q.wait();
            return true;
        }
    }
#endif
#if defined(FASTTREE_ACPP_HAS_ROCPRIM)
    if constexpr (std::is_integral_v<KeyT>) {
        if (q.get_backend() == sycl::backend::hip) {
            const unsigned int end_bit    = static_cast<unsigned int>(sizeof(KeyT) * 8);
            size_t             temp_bytes = 0;
            KeyT              *dk         = scratch.obtain<KeyT>(n);
            ValT              *dv         = HasVals ? scratch.obtain<ValT>(n) : nullptr;
            if constexpr (HasVals) {
                rocprim::radix_sort_pairs(
                    nullptr, temp_bytes, keys, dk, vals, dv, n, 0, end_bit
                );
            } else {
                rocprim::radix_sort_keys(nullptr, temp_bytes, keys, dk, n, 0, end_bit);
            }
            std::byte *d_tmp = scratch.obtain<std::byte>(std::max<size_t>(1, temp_bytes));
            q.submit([&](sycl::handler &h) {
                h.AdaptiveCpp_enqueue_custom_operation([=](sycl::interop_handle &ih) {
                    auto   stream = ih.get_native_queue<sycl::backend::hip>();
                    size_t tb     = temp_bytes;
                    if constexpr (HasVals) {
                        rocprim::radix_sort_pairs(
                            d_tmp, tb, keys, dk, vals, dv, n, 0, end_bit, stream
                        );
                    } else {
                        rocprim::radix_sort_keys(
                            d_tmp, tb, keys, dk, n, 0, end_bit, stream
                        );
                    }
                });
            });
            q.memcpy(keys, dk, n * sizeof(KeyT));
            if constexpr (HasVals) q.memcpy(vals, dv, n * sizeof(ValT));
            q.wait();
            return true;
        }
    }
#endif
    (void)q;
    (void)scratch;
    (void)keys;
    (void)vals;
    (void)n;
    return false;
}

template <bool HasVals, typename KeyT, typename ValT>
inline void sycl_radix_sort(sycl::queue &q, KeyT *keys, ValT *vals, size_t n) {
    if (n <= 1) return;
    if (!q.is_in_order()) q.wait();
    hipsycl::algorithms::util::allocation_group scratch{&acpp_sort_cache(), q.get_device()};
    if (try_vendor_radix_sort<HasVals>(q, scratch, keys, vals, n)) return;

    using Traits                 = RadixKeyTraits<KeyT>;
    constexpr size_t kRadix      = 256;
    const size_t     num_tiles   = std::min<size_t>(256, (n + 255) / 256);
    const size_t     tile_sz     = (n + num_tiles - 1) / num_tiles;
    const size_t     hist_total  = kRadix * num_tiles;

    KeyT   *dk     = scratch.obtain<KeyT>(n);
    ValT   *dv     = HasVals ? scratch.obtain<ValT>(n) : nullptr;
    size_t *d_hist = scratch.obtain<size_t>(hist_total);
    size_t *d_offs = scratch.obtain<size_t>(hist_total);

    KeyT *k_src = keys;
    KeyT *k_dst = dk;
    ValT *v_src = vals;
    ValT *v_dst = dv;

    for (size_t pass = 0; pass < Traits::num_passes; ++pass) {
        q.parallel_for(sycl::range<1>(num_tiles), [=](sycl::id<1> tid) {
            const size_t t  = tid[0];
            const size_t lo = t * tile_sz;
            const size_t hi = (lo + tile_sz < n) ? (lo + tile_sz) : n;
            size_t       local_hist[kRadix] = {};
            for (size_t i = lo; i < hi; ++i) {
                ++local_hist[Traits::extract_byte(k_src[i], pass)];
            }
            for (size_t b = 0; b < kRadix; ++b) {
                d_hist[b * num_tiles + t] = local_hist[b];
            }
        });

        {
            hipsycl::algorithms::util::allocation_group scan_scratch{
                &acpp_sort_cache(), q.get_device()
            };
            hipsycl::algorithms::exclusive_scan(
                q, scan_scratch, d_hist, d_hist + hist_total, d_offs, size_t{0}
            ).wait();
        }

        q.parallel_for(sycl::range<1>(num_tiles), [=](sycl::id<1> tid) {
            const size_t t  = tid[0];
            const size_t lo = t * tile_sz;
            const size_t hi = (lo + tile_sz < n) ? (lo + tile_sz) : n;
            size_t       pos[kRadix];
            for (size_t b = 0; b < kRadix; ++b) {
                pos[b] = d_offs[b * num_tiles + t];
            }
            for (size_t i = lo; i < hi; ++i) {
                const unsigned b   = Traits::extract_byte(k_src[i], pass);
                const size_t   idx = pos[b]++;
                k_dst[idx]         = k_src[i];
                if constexpr (HasVals) v_dst[idx] = v_src[i];
            }
        });

        KeyT *tk = k_src;
        k_src    = k_dst;
        k_dst    = tk;
        if constexpr (HasVals) {
            ValT *tv = v_src;
            v_src    = v_dst;
            v_dst    = tv;
        }
    }

    if (k_src != keys) {
        q.memcpy(keys, k_src, n * sizeof(KeyT));
        if constexpr (HasVals) q.memcpy(vals, v_src, n * sizeof(ValT));
    }
    q.wait();
}

} // namespace detail

template <typename KeyT>
inline void sort_keys(sycl::queue &q, KeyT *keys, size_t n) {
    if (n <= 1) return;
    if constexpr (detail::RadixKeyTraits<KeyT>::supported) {
        detail::sycl_radix_sort<false, KeyT, uint8_t>(q, keys, nullptr, n);
    } else {
        if (!q.is_in_order()) q.wait();
        hipsycl::algorithms::sort(q, keys, keys + n, std::less<KeyT>{}).wait();
    }
}

template <typename KeyT, typename ValT>
inline void sort_by_key(sycl::queue &q, KeyT *keys, ValT *vals, size_t n) {
    if (n <= 1) return;
    if constexpr (detail::RadixKeyTraits<KeyT>::supported) {
        detail::sycl_radix_sort<true>(q, keys, vals, n);
    } else {
        if (!q.is_in_order()) q.wait();
        hipsycl::algorithms::util::allocation_group scratch{
            &detail::acpp_sort_cache(), q.get_device()
        };
        size_t *d_perm = scratch.obtain<size_t>(n);
        KeyT   *dk     = scratch.obtain<KeyT>(n);
        ValT   *dv     = scratch.obtain<ValT>(n);
        q.parallel_for(sycl::range<1>(n), [=](sycl::id<1> idx) { d_perm[idx[0]] = idx[0]; });
        hipsycl::algorithms::sort(q, d_perm, d_perm + n, [=](size_t a, size_t b) {
            return (keys[a] < keys[b]) || (!(keys[b] < keys[a]) && a < b);
        });
        q.parallel_for(sycl::range<1>(n), [=](sycl::id<1> idx) {
            const size_t i = idx[0];
            dk[i]          = keys[d_perm[i]];
            dv[i]          = vals[d_perm[i]];
        });
        q.memcpy(keys, dk, n * sizeof(KeyT));
        q.memcpy(vals, dv, n * sizeof(ValT));
        q.wait();
    }
}

template <typename KeyT, typename ValT>
inline void stable_sort_by_key(sycl::queue &q, KeyT *keys, ValT *vals, size_t n) {
    sort_by_key(q, keys, vals, n);
}

#endif // !defined(__ACPP__) && !defined(__HIPSYCL__)

} // namespace fasttree::alg

#endif // SYCL_FASTTREE_SYCL_SORT_HPP

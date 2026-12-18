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
 *   - Under Intel DPC++: delegates directly to `oneapi::dpl::sort` / `sort_by_key`.
 *   - Under AdaptiveCpp: dispatches integral keys to `cub::DeviceRadixSort` on CUDA or
 *     `rocprim::radix_sort_*` on ROCm/HIP when available; otherwise executes a portable,
 *     stable SYCL 8-bit LSD radix sort (histogram -> `hipsycl::algorithms::exclusive_scan`
 *     -> scatter) on both CPU (`omp.accelerated`) and GPU, supporting integral keys and
 *     multi-word `fasttree::sfc_key` structs (including 128-bit emulated words).
 */

#include <sycl/sycl.hpp>

#if !defined(__ACPP__) && !defined(__HIPSYCL__)
#include <oneapi/dpl/algorithm>
#include <oneapi/dpl/execution>
#else
#include <hipSYCL/algorithms/algorithm.hpp>
#include <hipSYCL/algorithms/numeric.hpp>
#include <hipSYCL/algorithms/util/allocation_cache.hpp>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <type_traits>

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

#if !defined(__ACPP__) && !defined(__HIPSYCL__)

template <typename KeyT>
inline void sort_keys(sycl::queue &q, KeyT *keys, size_t n) {
    if (n <= 1) return;
    auto policy = oneapi::dpl::execution::make_device_policy(q);
    oneapi::dpl::sort(policy, keys, keys + n);
}

template <typename KeyT, typename ValT>
inline void sort_by_key(sycl::queue &q, KeyT *keys, ValT *vals, size_t n) {
    if (n <= 1) return;
    auto policy = oneapi::dpl::execution::make_device_policy(q);
    oneapi::dpl::sort_by_key(policy, keys, keys + n, vals);
}

#else // AdaptiveCpp / hipSYCL backend

namespace detail {

inline hipsycl::algorithms::util::allocation_cache &acpp_sort_cache() {
    static hipsycl::algorithms::util::allocation_cache cache{
        hipsycl::algorithms::util::allocation_type::device
    };
    return cache;
}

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

#endif // !defined(__ACPP__) && !defined(__HIPSYCL__)

} // namespace fasttree::alg

#endif // SYCL_FASTTREE_SYCL_SORT_HPP

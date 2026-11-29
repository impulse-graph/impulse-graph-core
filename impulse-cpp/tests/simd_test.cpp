#include "impulse_simd.h"
#include "vm/opcodes/shared/vm_simd_kernels.hpp"
#include "hwy/targets.h"
#include <algorithm>
#include <iostream>
#include <vector>
#include <cassert>
#include <cmath>
#include <limits>

void test_target_name() {
    const char* target_name = impulse_simd_get_target_name();
    std::cout << "[SIMD Test] Active Highway Dynamic Target: " << target_name << std::endl;
    assert(target_name != nullptr);
}

void test_dot_product() {
    const size_t N = 1000;
    std::vector<float> a(N), b(N);
    float expected_sum = 0.0f;
    for (size_t i = 0; i < N; ++i) {
        a[i] = static_cast<float>(i + 1) * 0.1f;
        b[i] = 2.0f;
        expected_sum += a[i] * b[i];
    }

    float res = impulse_simd_dot_product_f32(a.data(), b.data(), N);
    std::cout << "[SIMD Test] Dot Product (N=1000): " << res << " (expected: " << expected_sum << ")" << std::endl;
    assert(std::abs(res - expected_sum) < 1e-3f);
}

void test_vector_sum() {
    const size_t N = 512;
    std::vector<float> a(N), b(N), out(N, 0.0f);
    for (size_t i = 0; i < N; ++i) {
        a[i] = static_cast<float>(i);
        b[i] = static_cast<float>(N - i);
    }

    impulse_status_t status = impulse_simd_vector_sum_f32(a.data(), b.data(), out.data(), N);
    assert(status == IMPULSE_OK);
    (void)status;

    for (size_t i = 0; i < N; ++i) {
        assert(out[i] == static_cast<float>(N));
    }
    std::cout << "[SIMD Test] Vector Sum (N=512): PASSED" << std::endl;
}

void test_sorted_intersection() {
    std::vector<uint32_t> a = {1, 5, 10, 15, 20, 25, 30, 40, 50};
    std::vector<uint32_t> b = {2, 5, 8, 10, 20, 30, 60};
    std::vector<uint32_t> out(std::max(a.size(), b.size()));
    size_t count = 0;

    impulse_status_t status = impulse_simd_intersect_sorted_u32(a.data(), a.size(), b.data(), b.size(), out.data(), &count);
    assert(status == IMPULSE_OK);
    (void)status;
    assert(count == 4);
    assert(out[0] == 5);
    assert(out[1] == 10);
    assert(out[2] == 20);
    assert(out[3] == 30);

    std::cout << "[SIMD Test] Sorted Intersection (Count=4): PASSED" << std::endl;
}

void test_simd_mcdc_boundaries() {
    std::cout << "[SIMD Test] Running MC/DC Boundary & Null Argument Tests..." << std::endl;

    // 1. Null and len == 0 checks for dot product
    float fa[] = { 1.0f, 2.0f, 3.0f };
    float fb[] = { 4.0f, 5.0f, 6.0f };
    float fout[8] = { 0.0f };
    size_t count = 0;

    assert(impulse_simd_dot_product_f32(nullptr, fb, 3) == 0.0f);
    assert(impulse_simd_dot_product_f32(fa, nullptr, 3) == 0.0f);
    assert(impulse_simd_dot_product_f32(fa, fb, 0) == 0.0f);

    // 2. Vector Sum Null & len == 0 checks
    assert(impulse_simd_vector_sum_f32(nullptr, fb, fout, 3) == IMPULSE_ERR_INVALID_ARGUMENT);
    assert(impulse_simd_vector_sum_f32(fa, nullptr, fout, 3) == IMPULSE_ERR_INVALID_ARGUMENT);
    assert(impulse_simd_vector_sum_f32(fa, fb, nullptr, 3) == IMPULSE_ERR_INVALID_ARGUMENT);
    assert(impulse_simd_vector_sum_f32(fa, fb, fout, 0) == IMPULSE_OK);

    // 3. Intersect Sorted U32 Null checks & len == 0 checks
    uint32_t ua[] = { 1, 3, 5, 7 };
    uint32_t ub[] = { 2, 3, 6, 7 };
    uint32_t uout[8] = { 0 };

    assert(impulse_simd_intersect_sorted_u32(nullptr, 4, ub, 4, uout, &count) == IMPULSE_ERR_INVALID_ARGUMENT);
    assert(impulse_simd_intersect_sorted_u32(ua, 4, nullptr, 4, uout, &count) == IMPULSE_ERR_INVALID_ARGUMENT);
    assert(impulse_simd_intersect_sorted_u32(ua, 4, ub, 4, nullptr, &count) == IMPULSE_ERR_INVALID_ARGUMENT);
    assert(impulse_simd_intersect_sorted_u32(ua, 4, ub, 4, uout, nullptr) == IMPULSE_ERR_INVALID_ARGUMENT);
    assert(impulse_simd_intersect_sorted_u32(ua, 0, ub, 4, uout, &count) == IMPULSE_OK && count == 0);
    assert(impulse_simd_intersect_sorted_u32(ua, 4, ub, 0, uout, &count) == IMPULSE_OK && count == 0);

    // 4. Reduce Sum F32 Null & len == 0
    assert(impulse_simd_reduce_sum_f32(nullptr, 3) == 0.0f);
    assert(impulse_simd_reduce_sum_f32(fa, 0) == 0.0f);
    assert(std::abs(impulse_simd_reduce_sum_f32(fa, 3) - 6.0f) < 1e-4f);

    // 5. Vector Scale F32 Null & len == 0
    assert(impulse_simd_vector_scale_f32(nullptr, 2.0f, 3) == IMPULSE_ERR_INVALID_ARGUMENT);
    assert(impulse_simd_vector_scale_f32(fa, 2.0f, 0) == IMPULSE_OK);
    assert(impulse_simd_vector_scale_f32(fa, 2.0f, 3) == IMPULSE_OK);
    assert(fa[0] == 2.0f && fa[1] == 4.0f && fa[2] == 6.0f);

    // 6. Vector Mul F32 Null & len == 0
    assert(impulse_simd_vector_mul_f32(nullptr, fb, 3) == IMPULSE_ERR_INVALID_ARGUMENT);
    assert(impulse_simd_vector_mul_f32(fa, nullptr, 3) == IMPULSE_ERR_INVALID_ARGUMENT);
    assert(impulse_simd_vector_mul_f32(fa, fb, 0) == IMPULSE_OK);
    assert(impulse_simd_vector_mul_f32(fa, fb, 3) == IMPULSE_OK);
    assert(fa[0] == 8.0f && fa[1] == 20.0f && fa[2] == 36.0f);

    // 7. SIMD boundary lane lengths across various widths (1, W-1, W, W+1, 2W)
    std::vector<size_t> test_lengths = { 1, 2, 3, 4, 5, 7, 8, 9, 15, 16, 17, 31, 32, 33, 64, 65, 127, 128, 129 };
    for (size_t len : test_lengths) {
        std::vector<float> vec_a(len, 1.5f);
        std::vector<float> vec_b(len, 2.0f);
        std::vector<float> vec_out(len, 0.0f);

        float dot = impulse_simd_dot_product_f32(vec_a.data(), vec_b.data(), len);
        float expected_dot = static_cast<float>(len) * 3.0f;
        if (len > 0) {
            assert(std::abs(dot - expected_dot) < 1e-2f);
        }

        impulse_status_t r_sum = impulse_simd_vector_sum_f32(vec_a.data(), vec_b.data(), vec_out.data(), len);
        assert(r_sum == IMPULSE_OK);
        for (size_t k = 0; k < len; ++k) {
            assert(std::abs(vec_out[k] - 3.5f) < 1e-4f);
        }

        float r_red = impulse_simd_reduce_sum_f32(vec_a.data(), len);
        float expected_red = static_cast<float>(len) * 1.5f;
        if (len > 0) {
            assert(std::abs(r_red - expected_red) < 1e-2f);
        }

        impulse_status_t r_scale = impulse_simd_vector_scale_f32(vec_a.data(), 2.0f, len);
        assert(r_scale == IMPULSE_OK);
        for (size_t k = 0; k < len; ++k) {
            assert(std::abs(vec_a[k] - 3.0f) < 1e-4f);
        }

        impulse_status_t r_mul = impulse_simd_vector_mul_f32(vec_a.data(), vec_b.data(), len);
        assert(r_mul == IMPULSE_OK);
        for (size_t k = 0; k < len; ++k) {
            assert(std::abs(vec_a[k] - 6.0f) < 1e-4f);
        }
    }
}

void test_vm_simd_hwy_mcdc_all_targets() {
    std::cout << "[SIMD Test] Testing vm_simd_hwy.cpp kernels across all supported Highway targets..." << std::endl;

    const double qnan = std::numeric_limits<double>::quiet_NaN();
    std::vector<int64_t> targets = hwy::SupportedAndGeneratedTargets();
    if (std::find(targets.begin(), targets.end(), int64_t(HWY_SCALAR)) == targets.end()) {
        targets.push_back(int64_t(HWY_SCALAR));
    }
    assert(!targets.empty());

    for (int64_t tgt : targets) {
        hwy::DisableTargets(~tgt);

        // Exercise n = 0, small tail (7), exact 64 (full SIMD word), 65 (full + tail), 131 (multi-word + 4*N + tail)
        const uint32_t lengths[] = { 0u, 1u, 7u, 64u, 65u, 131u };
        for (uint32_t n : lengths) {
            const size_t sz = (n == 0u) ? 1u : static_cast<size_t>(n);
            const size_t nwords = (n == 0u) ? 1u : static_cast<size_t>((n + 63u) >> 6);
            std::vector<double> a(sz, 4.0), b(sz, 2.0), out(sz, 0.0);
            std::vector<uint64_t> av(nwords, ~0ULL), bv(nwords, ~0ULL), ov(nwords, 0ULL), od(nwords, 0ULL);

            for (uint32_t i = 0; i < n; ++i) {
                a[i] = static_cast<double>(i + 1);
                b[i] = (i % 5 == 0) ? 2.0 : static_cast<double>((i % 7) + 1);
            }

            // 1. f64_arith_vec: subops 0..3 + invalid default (99), plus division by zero
            for (uint8_t sub : { uint8_t(0), uint8_t(1), uint8_t(2), uint8_t(3), uint8_t(99) }) {
                impulse::vm::simd::f64_arith_vec(sub, a.data(), b.data(), out.data(), n);
            }
            if (n > 0) {
                b[0] = 0.0;
                if (n > 64) b[64] = 0.0;
                impulse::vm::simd::f64_arith_vec(3u, a.data(), b.data(), out.data(), n);
                assert(std::isnan(out[0]));
                b[0] = 2.0;
                if (n > 64) b[64] = 2.0;
            }

            // 2. f64_arith_scalar: subops 0..3 (nonzero and zero divisor) + default
            for (uint8_t sub : { uint8_t(0), uint8_t(1), uint8_t(2), uint8_t(3), uint8_t(99) }) {
                impulse::vm::simd::f64_arith_scalar(sub, a.data(), 2.0, out.data(), n);
            }
            impulse::vm::simd::f64_arith_scalar(3u, a.data(), 0.0, out.data(), n);
            if (n > 0) assert(std::isnan(out[0]));

            // 3. f64_arith_unary: subops 8, 9, 10 (pos + neg), 12, 13 + default
            if (n > 0) a[0] = -4.5;
            for (uint8_t sub : { uint8_t(8), uint8_t(9), uint8_t(10), uint8_t(12), uint8_t(13), uint8_t(99) }) {
                impulse::vm::simd::f64_arith_unary(sub, a.data(), out.data(), n);
            }
            if (n > 0) a[0] = 1.0;

            // 4. f64_pack_valid_words: null/non-null masks, zero in_m, has_b T/F, b_scalar_ok T/F, NaN & non-NaN
            impulse::vm::simd::f64_pack_valid_words(a.data(), nullptr, nullptr, false, true, ov.data(), n);
            impulse::vm::simd::f64_pack_valid_words(a.data(), av.data(), bv.data(), true, true, ov.data(), n);
            impulse::vm::simd::f64_pack_valid_words(a.data(), av.data(), nullptr, true, true, ov.data(), n);
            impulse::vm::simd::f64_pack_valid_words(a.data(), av.data(), nullptr, true, false, ov.data(), n);
            if (n > 0) {
                std::vector<double> a_nan = a;
                a_nan[0] = qnan;
                if (n > 64) a_nan[64] = qnan;
                impulse::vm::simd::f64_pack_valid_words(a_nan.data(), av.data(), bv.data(), true, true, ov.data(), n);
                assert((ov[0] & 1ULL) == 0ULL);
            }

            // 5. f64_arith_vec_valid: subops 0..3 + default, null/non-null/zero masks, NaN & clean
            for (uint8_t sub : { uint8_t(0), uint8_t(1), uint8_t(2), uint8_t(3), uint8_t(99) }) {
                impulse::vm::simd::f64_arith_vec_valid(sub, a.data(), b.data(), nullptr, nullptr, out.data(), ov.data(), n);
                impulse::vm::simd::f64_arith_vec_valid(sub, a.data(), b.data(), av.data(), bv.data(), out.data(), ov.data(), n);
            }
            {
                std::vector<uint64_t> zero_m(nwords, 0ULL);
                impulse::vm::simd::f64_arith_vec_valid(0u, a.data(), b.data(), zero_m.data(), bv.data(), out.data(), ov.data(), n);
                if (n > 0) assert(ov[0] == 0ULL);
            }
            if (n > 0) {
                std::vector<double> b_zero = b;
                b_zero[0] = 0.0;
                if (n > 64) b_zero[64] = 0.0;
                impulse::vm::simd::f64_arith_vec_valid(3u, a.data(), b_zero.data(), av.data(), bv.data(), out.data(), ov.data(), n);
                assert((ov[0] & 1ULL) == 0ULL);
            }

            // 6. f64_arith_scalar_valid: subop==3 && b_sc==0 (T,T), (T,F), (F,T), (F,F), NaN & zero mask
            impulse::vm::simd::f64_arith_scalar_valid(3u, a.data(), 0.0, av.data(), out.data(), ov.data(), n);
            impulse::vm::simd::f64_arith_scalar_valid(0u, a.data(), 0.0, av.data(), out.data(), ov.data(), n);
            for (uint8_t sub : { uint8_t(0), uint8_t(1), uint8_t(2), uint8_t(3), uint8_t(99) }) {
                impulse::vm::simd::f64_arith_scalar_valid(sub, a.data(), 2.0, nullptr, out.data(), ov.data(), n);
                impulse::vm::simd::f64_arith_scalar_valid(sub, a.data(), 2.0, av.data(), out.data(), ov.data(), n);
            }
            {
                std::vector<uint64_t> zero_m(nwords, 0ULL);
                impulse::vm::simd::f64_arith_scalar_valid(0u, a.data(), 2.0, zero_m.data(), out.data(), ov.data(), n);
            }
            if (n > 0) {
                std::vector<double> a_nan = a;
                a_nan[0] = qnan;
                impulse::vm::simd::f64_arith_scalar_valid(0u, a_nan.data(), 2.0, av.data(), out.data(), ov.data(), n);
                assert((ov[0] & 1ULL) == 0ULL);
            }

            // 7. f64_arith_unary_valid: subops 8, 9, 10, 12, 13 + default, negative sqrt (NaN), zero mask
            for (uint8_t sub : { uint8_t(8), uint8_t(9), uint8_t(10), uint8_t(12), uint8_t(13), uint8_t(99) }) {
                impulse::vm::simd::f64_arith_unary_valid(sub, a.data(), nullptr, out.data(), ov.data(), n);
                impulse::vm::simd::f64_arith_unary_valid(sub, a.data(), av.data(), out.data(), ov.data(), n);
            }
            {
                std::vector<uint64_t> zero_m(nwords, 0ULL);
                impulse::vm::simd::f64_arith_unary_valid(8u, a.data(), zero_m.data(), out.data(), ov.data(), n);
            }
            if (n > 0) {
                std::vector<double> a_neg = a;
                a_neg[0] = -9.0;
                impulse::vm::simd::f64_arith_unary_valid(10u, a_neg.data(), av.data(), out.data(), ov.data(), n);
                assert((ov[0] & 1ULL) == 0ULL);
            }

            // 8. f64_cmp_words: MC/DC for (scalar && (!b_sc_ok || isnan(b_sc))), all subops 0..5 + default,
            //    tail NaN on x only, y only, neither; zero in_m; partial mask
            // (scalar=true, b_sc_ok=false, b_sc=1.0) -> T
            impulse::vm::simd::f64_cmp_words(0u, a.data(), b.data(), true, 1.0, false, av.data(), bv.data(), ov.data(), od.data(), n);
            // (scalar=true, b_sc_ok=true, b_sc=qnan) -> T
            impulse::vm::simd::f64_cmp_words(0u, a.data(), b.data(), true, qnan, true, av.data(), bv.data(), ov.data(), od.data(), n);
            // (scalar=false, b_sc_ok=false, b_sc=qnan) -> F
            impulse::vm::simd::f64_cmp_words(0u, a.data(), b.data(), false, qnan, false, nullptr, nullptr, ov.data(), od.data(), n);
            // (scalar=true, b_sc_ok=true, b_sc=3.0) -> F, all subops
            for (uint8_t sub : { uint8_t(0), uint8_t(1), uint8_t(2), uint8_t(3), uint8_t(4), uint8_t(5), uint8_t(99) }) {
                impulse::vm::simd::f64_cmp_words(sub, a.data(), b.data(), true, 3.0, true, av.data(), nullptr, ov.data(), od.data(), n);
                impulse::vm::simd::f64_cmp_words(sub, a.data(), b.data(), false, 0.0, true, av.data(), bv.data(), ov.data(), od.data(), n);
            }
            {
                std::vector<uint64_t> zero_m(nwords, 0ULL);
                impulse::vm::simd::f64_cmp_words(0u, a.data(), b.data(), false, 0.0, true, zero_m.data(), bv.data(), ov.data(), od.data(), n);
                std::vector<uint64_t> partial_m(nwords, 0xAAAAAAAAAAAAAAAAULL);
                impulse::vm::simd::f64_cmp_words(2u, a.data(), b.data(), false, 0.0, true, partial_m.data(), bv.data(), ov.data(), od.data(), n);
            }
            if (n >= 3) {
                std::vector<double> ax = a, by = b;
                ax[0] = qnan; // x is NaN, y is finite
                by[1] = qnan; // x is finite, y is NaN
                impulse::vm::simd::f64_cmp_words(2u, ax.data(), by.data(), false, 0.0, true, av.data(), bv.data(), ov.data(), od.data(), n);
                assert((ov[0] & 1ULL) == 0ULL);
                assert((ov[0] & 2ULL) == 0ULL);
                assert((ov[0] & 4ULL) != 0ULL);
            }

            // 9. bitset_op_words: subops 0..3 + default
            for (uint8_t sub : { uint8_t(0), uint8_t(1), uint8_t(2), uint8_t(3), uint8_t(99) }) {
                impulse::vm::simd::bitset_op_words(sub, av.data(), bv.data(), ov.data(), nwords);
            }

            // 10. f64_sim_metric: metrics 0, 1 (normal + zero denom), 2, 3, invalid (4)
            (void)impulse::vm::simd::f64_sim_metric(0u, a.data(), b.data(), n);
            (void)impulse::vm::simd::f64_sim_metric(1u, a.data(), b.data(), n);
            std::vector<double> zeros(sz, 0.0);
            double cos_zero = impulse::vm::simd::f64_sim_metric(1u, zeros.data(), b.data(), n);
            assert(std::isnan(cos_zero));
            double neg_l2 = impulse::vm::simd::f64_sim_metric(2u, a.data(), b.data(), n);
            double pos_l2 = impulse::vm::simd::f64_sim_metric(3u, a.data(), b.data(), n);
            assert(std::fabs(neg_l2 + pos_l2) < 1e-9);
            double bad_m = impulse::vm::simd::f64_sim_metric(4u, a.data(), b.data(), n);
            assert(std::isnan(bad_m));
        }
    }

    // Restore all Highway targets
    hwy::DisableTargets(0);
    std::cout << "[SIMD Test] vm_simd_hwy.cpp MC/DC across " << targets.size() << " targets: PASSED" << std::endl;
}

int main() {
    std::cout << "--- Impulse Highway SIMD Unit Test Suite ---" << std::endl;
    test_target_name();
    test_dot_product();
    test_vector_sum();
    test_sorted_intersection();
    test_simd_mcdc_boundaries();
    test_vm_simd_hwy_mcdc_all_targets();
    std::cout << "All SIMD tests completed successfully!" << std::endl;
    return 0;
}

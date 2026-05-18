// ud_preprocess_generator.cpp
// =============================================================================
// Halide Generator: fused NV21/NV12 -> BGR resize -> rotate -> mean-subtract.
//
// This file is HOST-SIDE only. It is compiled into a binary that you run on
// your Linux/WSL desktop; the binary then emits a static library + header
// that the Android NDK build links against.
//
// Output spec (must match SNAP detector input):
//   - 384 x 384, BGR, float32, HWC interleaved
//   - value = float(bgr_pixel) - 128.0f
//
// YUV->BGR coefficients are intentionally identical to
//   viz_arm_neon::ics_yuv2rgb_bt709_neon (despite the name, it uses BT.601
//   full-range constants: 1.403 / 0.344 / 0.714 / 1.773, no Y-16 offset).
// =============================================================================

#include "Halide.h"
using namespace Halide;

class UDPreprocess : public Halide::Generator<UDPreprocess> {
public:
    // ---- Inputs ---------------------------------------------------------
    // Y plane: width * height bytes, row-major.
    Input<Buffer<uint8_t>> y_plane{"y_plane", 2};

    // UV plane: half-resolution in both dims, two interleaved chroma channels.
    // For NV21 the in-memory order is V,U; for NV12 it is U,V.
    // We model it as a 3D buffer [x = W/2, y = H/2, c = 2] with strides
    // chosen by the host wrapper to match the actual bi-planar layout.
    Input<Buffer<uint8_t>> uv_plane{"uv_plane", 3};

    Input<int> is_nv21{"is_nv21"};   // 1 = NV21, 0 = NV12
    Input<int> rotation{"rotation"}; // 0, 90, 180, 270 (clockwise)
    Input<int> in_w{"in_w"};
    Input<int> in_h{"in_h"};

    // ---- Output ---------------------------------------------------------
    // 384 x 384 x 3, float32, channel innermost (HWC interleaved).
    Output<Buffer<float>> out{"out", 3};

    void generate() {
        Var x("x"), y("y"), c("c");

        // -----------------------------------------------------------------
        // 1) Map output (x,y) coords back through rotation to source coords
        //    in the *unrotated* input image.
        //
        //    Forward path (what the original OpenCV code does):
        //       resize input(W,H) -> (out_w, out_h)  then  rotate clockwise.
        //
        //    To produce output pixel (x,y) we therefore need the source pixel
        //    that, after resize+rotate, lands at (x,y). Inversion table:
        //
        //      rot=0   : sx = x*W/383            sy = y*H/383
        //      rot=90  : sx = y*W/383            sy = (383-x)*H/383
        //      rot=180 : sx = (383-x)*W/383      sy = (383-y)*H/383
        //      rot=270 : sx = (383-y)*W/383      sy = x*H/383
        // -----------------------------------------------------------------
        Expr fx_scale = cast<float>(in_w - 1) / 383.0f;
        Expr fy_scale = cast<float>(in_h - 1) / 383.0f;

        Expr sx = select(rotation == 90,  cast<float>(y)         * fx_scale,
                  select(rotation == 180, cast<float>(383 - x)   * fx_scale,
                  select(rotation == 270, cast<float>(383 - y)   * fx_scale,
                                          cast<float>(x)         * fx_scale)));
        Expr sy = select(rotation == 90,  cast<float>(383 - x)   * fy_scale,
                  select(rotation == 180, cast<float>(383 - y)   * fy_scale,
                  select(rotation == 270, cast<float>(x)         * fy_scale,
                                          cast<float>(y)         * fy_scale)));

        // -----------------------------------------------------------------
        // 2) Bilinear sample of Y plane (luma).
        // -----------------------------------------------------------------
        Func y_clamped = BoundaryConditions::repeat_edge(y_plane);
        Expr ix0 = cast<int>(floor(sx));
        Expr iy0 = cast<int>(floor(sy));
        Expr fx  = sx - cast<float>(ix0);
        Expr fy  = sy - cast<float>(iy0);

        Expr Y00 = cast<float>(y_clamped(ix0,     iy0));
        Expr Y10 = cast<float>(y_clamped(ix0 + 1, iy0));
        Expr Y01 = cast<float>(y_clamped(ix0,     iy0 + 1));
        Expr Y11 = cast<float>(y_clamped(ix0 + 1, iy0 + 1));

        Expr Y_bilinear = (Y00 * (1.0f - fx) + Y10 * fx) * (1.0f - fy)
                        + (Y01 * (1.0f - fx) + Y11 * fx) * fy;

        // -----------------------------------------------------------------
        // 3) Sample UV plane at half-resolution coords. Nearest-neighbour
        //    matches the existing NEON pipeline (which doesn't bilinear UV).
        // -----------------------------------------------------------------
        Func uv_clamped = BoundaryConditions::repeat_edge(uv_plane);
        Expr uvx = ix0 / 2;
        Expr uvy = iy0 / 2;

        // For NV21: channel 0 = V, channel 1 = U.
        // For NV12: channel 0 = U, channel 1 = V.
        Expr V_ = cast<float>(select(is_nv21 == 1,
                                     uv_clamped(uvx, uvy, 0),
                                     uv_clamped(uvx, uvy, 1)));
        Expr U_ = cast<float>(select(is_nv21 == 1,
                                     uv_clamped(uvx, uvy, 1),
                                     uv_clamped(uvx, uvy, 0)));

        // -----------------------------------------------------------------
        // 4) YUV -> BGR. Coefficients match viz_arm_neon::ics_yuv2rgb_bt709_neon.
        //    These are BT.601 full-range (no Y-16 offset).
        // -----------------------------------------------------------------
        Expr Cb = U_ - 128.0f;
        Expr Cr = V_ - 128.0f;

        Expr R_ = Y_bilinear + 1.403f * Cr;
        Expr G_ = Y_bilinear - 0.344f * Cb - 0.714f * Cr;
        Expr B_ = Y_bilinear + 1.773f * Cb;

        // BGR ordering: c=0 -> B, c=1 -> G, c=2 -> R (matches cv::Mat default).
        Expr bgr_chan = select(c == 0, B_,
                        select(c == 1, G_, R_));

        // Saturate to [0, 255] then subtract 128 (the normalize step).
        Expr clamped = clamp(bgr_chan, 0.0f, 255.0f);

        Func pre("pre");
        pre(c, x, y) = clamped - 128.0f;

        out(c, x, y) = pre(c, x, y);

        // -----------------------------------------------------------------
        // 5) Schedule. THIS IS THE KNOB YOU TUNE FOR PERFORMANCE.
        //
        //    Output strides are forced to HWC interleaved layout so the host
        //    cv::Mat(384, 384, CV_32FC3) is binary-compatible with what the
        //    AOT function writes.
        //
        //    Initial schedule: tile + vectorize across x, parallelize over y.
        //    Channel loop is unrolled (extent=3) so the inner BGR triple
        //    becomes a 3-float burst write per pixel (NEON VST3-like).
        //
        //    On Snapdragon 8-series this typically gives 2-3x over scalar
        //    OpenCV but you'll need to tune tile sizes vs the existing
        //    hand-NEON path for a real win. See halide_gen/README.md for
        //    a tuning checklist.
        // -----------------------------------------------------------------
        out.dim(0).set_stride(1).set_extent(3);   // c innermost, stride 1
        out.dim(1).set_stride(3);                 // x stride 3 floats
        out.dim(2).set_stride(3 * 384);           // y stride 3*W floats
        out.bound(c, 0, 3).bound(x, 0, 384).bound(y, 0, 384);

        Var xo("xo"), yo("yo"), xi("xi"), yi("yi");
        out.reorder(c, x, y)
           .unroll(c)
           .tile(x, y, xo, yo, xi, yi, 32, 16)
           .vectorize(xi, 8)
           .parallel(yo);

        pre.compute_at(out, xo).vectorize(x, 8).unroll(c);
    }
};

HALIDE_REGISTER_GENERATOR(UDPreprocess, ud_preprocess)

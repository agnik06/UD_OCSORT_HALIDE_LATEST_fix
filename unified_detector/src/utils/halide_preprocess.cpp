// halide_preprocess.cpp
// =============================================================================
// C++ wrapper that calls the AOT-compiled Halide preprocess pipeline.
//
// When -DUSE_HALIDE_PREPROCESS is defined AND the input is NV21/NV12 AND
// the target size is 384x384, the wrapper invokes the Halide AOT function.
// In every other case it falls back to the existing OpenCV / viz_arm_neon
// path (preprocess_image + normalize_image), which keeps behavior identical
// to the unmodified codebase.
//
// This file ALWAYS compiles. Without USE_HALIDE_PREPROCESS the function
// behaves exactly like the inlined preprocess+normalize pair, so the build
// is safe to merge before the AOT artifacts have been produced.
// =============================================================================

#include "image_utils.hpp"
#include "core/logger/logger.hpp"

#ifdef USE_HALIDE_PREPROCESS
#include "ud_preprocess_aot.h"
#include "HalideBuffer.h"
#endif

bool preprocess_detector_input_halide(
    char* image_buffer, int width, int height,
    int target_width, int target_height,
    int image_rotation,
    unified_detector::UnifiedDetector::UNIFIED_DETECTOR_EXECUTE_PARAM::ImageFormat image_format,
    DetectorPreprocessResult& result)
{
    using IF = unified_detector::UnifiedDetector::UNIFIED_DETECTOR_EXECUTE_PARAM::ImageFormat;
    const bool is_yuv = (image_format == IF::NV21) || (image_format == IF::NV12);

#ifdef USE_HALIDE_PREPROCESS
    // Halide path is only valid for NV21/NV12 at the model's native size.
    // Anything else (RGBA, BGR, non-384) drops to the OpenCV fallback below.
    // Even W/H is required: the UV-plane wrapper below assumes a chroma row
    // stride of `width` bytes, which is the true NV21/NV12 row pitch only when
    // width is even. Odd width would read 1 byte short per chroma row and
    // corrupt the output. This guard keeps the Halide path safe for any
    // future live-camera resolution; production camera previews are always
    // even-dimensioned, so this should never reject a real frame.
    const bool even_dims = (width % 2 == 0) && (height % 2 == 0);
    if (is_yuv && target_width == 384 && target_height == 384 &&
        width > 0 && height > 0 && even_dims) {

        // ---- Wrap the Y plane (no copy) -------------------------------------
        auto* y_data = reinterpret_cast<uint8_t*>(image_buffer);
        Halide::Runtime::Buffer<uint8_t> y_buf(y_data, width, height);

        // ---- Wrap the UV plane (no copy) ------------------------------------
        // NV21/NV12 has the chroma plane immediately after Y. The chroma plane
        // is half-resolution in BOTH dims, with two interleaved chroma channels
        // per sample. Layout in memory (NV21):
        //
        //   byte: V00 U00 V01 U01 ... V0,W/2-1 U0,W/2-1   <- chroma row 0
        //   byte: V10 U10 V11 U11 ...                     <- chroma row 1
        //   ...
        //
        // We model this as a 3D buffer with strides:
        //   x: stride 2  (each x-step skips one V-U pair)
        //   y: stride W  (each y-step skips one chroma row, which is W bytes
        //                 because W/2 samples * 2 bytes per sample)
        //   c: stride 1  (V is byte 0, U is byte 1 — for NV21)
        auto* uv_data = y_data + (size_t)width * height;
        halide_dimension_t uv_dims[3] = {
            { 0, width  / 2, 2 },
            { 0, height / 2, width },
            { 0, 2,           1 }
        };
        Halide::Runtime::Buffer<uint8_t> uv_buf(uv_data, 3, uv_dims);

        // ---- Allocate the float output as a cv::Mat -------------------------
        // The Halide function writes directly into this Mat's memory.
        result.input_f32.create(target_height, target_width, CV_32FC3);

        // Read the actual y-stride from the Mat; OpenCV may pad rows for
        // alignment on some builds. Hard-coding 3*384 would be fragile.
        const int y_stride_floats = static_cast<int>(result.input_f32.step[0] / sizeof(float));

        halide_dimension_t out_dims[3] = {
            { 0, 3,            1 },                  // c stride 1 (innermost)
            { 0, target_width, 3 },                  // x stride 3 floats
            { 0, target_height, y_stride_floats }    // y stride = mat row stride
        };
        Halide::Runtime::Buffer<float> out_buf(
            reinterpret_cast<float*>(result.input_f32.data), 3, out_dims);

        // ---- Call the AOT function ------------------------------------------
        const int is_nv21 = (image_format == IF::NV21) ? 1 : 0;
        int rc = ud_preprocess_aot(y_buf, uv_buf, is_nv21,
                                   image_rotation, width, height, out_buf);
        if (rc != 0) {
            LOGV("VZ Debug: ud_preprocess_aot returned non-zero (%d), falling back", rc);
            // Fall through to OpenCV path below.
        } else {
            // Downstream consumers in detector_execute
            //   - detector_utils::get_boxes_from_2D_tensors(final_boxes, image)
            //   - pet_roi_filterer->filter(result_boxes, image, mode)
            //   - text_roi_filterer->filter(result_boxes, image, mode)
            // all read `image.cols` and `image.rows` (and nothing else) from
            // the bgr_u8 Mat. If we leave bgr_u8 empty here, cols/rows are 0
            // and every detection box collapses to (0,0,0,0) and the filterers
            // either divide by zero or index out of bounds -> crash.
            //
            // Previous comment claimed DUMPBOX was the only consumer of bgr_u8
            // and skipped this step in release builds to save ~0.04 ms of cache
            // pollution from a 1.7 MB float-to-uint8 pass. That comment was
            // wrong — the three call sites above also need it (for dimensions
            // only). The fix: allocate a properly-sized cv::Mat header so
            // .cols / .rows are correct, but skip the actual pixel conversion
            // unless DUMPBOX is on (we don't need the pixel data in release).
            // create() costs one ~400 KB allocation per frame with no data
            // write, so the original cache-pollution concern doesn't apply.
            result.bgr_u8.create(target_height, target_width, CV_8UC3);
#ifdef DUMPBOX
            // DUMPBOX needs the actual pixel data (image is written to disk),
            // so do the full inverse-normalize float-to-uint8 pass.
            result.input_f32.convertTo(result.bgr_u8, CV_8UC3, 1.0, 128.0);
#endif

#ifdef HALIDE_NUMERIC_CHECK
            // Optional: cross-check against the OpenCV reference.
            cv::Mat ref_bgr = preprocess_image(image_buffer, width, height,
                                               target_width, target_height,
                                               image_rotation, image_format);
            cv::Mat ref_f32 = normalize_image(ref_bgr,
                                              {128.0f, 128.0f, 128.0f},
                                              {1.0f, 1.0f, 1.0f});
            cv::Mat diff;
            cv::absdiff(ref_f32, result.input_f32, diff);
            double max_err = 0.0;
            cv::minMaxLoc(diff, nullptr, &max_err);
            LOGV("VZ Debug: HALIDE_NUMERIC_CHECK max_abs_err=%f", max_err);
#endif
            return true;
        }
    }
#endif // USE_HALIDE_PREPROCESS

    // ---- Fallback: bit-exact with the original codebase --------------------
    result.bgr_u8 = preprocess_image(image_buffer, width, height,
                                     target_width, target_height,
                                     image_rotation, image_format);
    if (result.bgr_u8.empty()) return false;
    result.input_f32 = normalize_image(result.bgr_u8,
                                       {128.0f, 128.0f, 128.0f},
                                       {1.0f, 1.0f, 1.0f});
    return !result.input_f32.empty();
}

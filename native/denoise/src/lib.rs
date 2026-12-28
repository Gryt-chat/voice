// DeepFilterNet3 for the mic, as C calls on a buffer of any length.
// Output runs one hop (480 samples, 10 ms) behind the input, on top of the model's own 30 ms.
use df::tract::{DfParams, DfTract, ReduceMask, RuntimeParams};
use ndarray::{ArrayView2, ArrayViewMut2};
use std::collections::VecDeque;
use std::ffi::{c_char, CStr};

pub struct Denoiser {
    df: DfTract,
    input: Vec<f32>,
    frame: Vec<f32>,
    output: VecDeque<f32>,
}

// model: the path of DeepFilterNet3_onnx.tar.gz, in UTF-8. NULL back when it can't be read.
#[no_mangle]
pub unsafe extern "C" fn gv_denoise_new(model: *const c_char) -> *mut Denoiser {
    let Ok(path) = CStr::from_ptr(model).to_str() else { return std::ptr::null_mut() };
    let Ok(params) = DfParams::new(path.into()) else { return std::ptr::null_mut() };
    // The settings libDF's own C API uses, which is what the benchmark measured.
    let rp = RuntimeParams::default_with_ch(1)
        .with_atten_lim(100.)
        .with_thresholds(-15., 35., 35.)
        .with_post_filter(0.)
        .with_mask_reduce(ReduceMask::MAX);
    let Ok(df) = DfTract::new(params, &rp) else { return std::ptr::null_mut() };
    let hop = df.hop_size;
    Box::into_raw(Box::new(Denoiser { df, input: Vec::with_capacity(hop), frame: vec![0.; hop], output: vec![0.; hop].into() }))
}

// d from gv_denoise_new, buf holding n samples.
#[no_mangle]
pub unsafe extern "C" fn gv_denoise_process(d: *mut Denoiser, buf: *mut f32, n: usize) {
    let d = &mut *d;
    let hop = d.df.hop_size;
    for x in std::slice::from_raw_parts_mut(buf, n) {
        d.input.push(*x);
        if d.input.len() == hop {
            let noisy = ArrayView2::from_shape((1, hop), &d.input).unwrap();
            let enh = ArrayViewMut2::from_shape((1, hop), &mut d.frame).unwrap();
            if d.df.process(noisy, enh).is_err() {
                d.frame.copy_from_slice(&d.input);
            }
            d.output.extend(&d.frame);
            d.input.clear();
        }
        *x = d.output.pop_front().unwrap_or(0.);
    }
}

// d from gv_denoise_new; drops the model and its buffers.
#[no_mangle]
pub unsafe extern "C" fn gv_denoise_free(d: *mut Denoiser) {
    if !d.is_null() {
        drop(Box::from_raw(d));
    }
}

//! Decoders for VP9 and AV1 on top of FFmpeg (core/ffshim/ffshim.c).
//!
//! The GPU of the laptop decodes them (D3D11VA) where its driver can; AV1 falls back to
//! libdav1d (the CPU) when it cannot. Pictures come out as 8-bit YUV 4:2:0, the same way the
//! runtime's own H.264 and H.265 decoders hand theirs over: as `Shot`.
use crate::video::*;
use std::collections::VecDeque;
use std::rc::Rc;

#[cfg(have_ffmpeg)]
mod ff {
    use super::*;
    use std::os::raw::c_int;

    #[repr(C)]
    pub struct Ff {
        _p: [u8; 0],
    }
    extern "C" {
        pub fn ff_open(codec: c_int, extra: *const u8, extra_n: c_int) -> *mut Ff;
        pub fn ff_push(f: *mut Ff, d: *const u8, n: c_int, pts: i64) -> c_int;
        pub fn ff_drain(f: *mut Ff) -> c_int;
        pub fn ff_recv(f: *mut Ff) -> c_int;
        pub fn ff_out(f: *mut Ff, w: *mut c_int, h: *mut c_int, pts: *mut i64) -> *const u8;
        pub fn ff_flush(f: *mut Ff);
        pub fn ff_close(f: *mut Ff);
    }
    pub fn available() -> bool {
        unsafe {
            let f = ff_open(0, std::ptr::null(), 0);
            if f.is_null() {
                return false;
            }
            ff_close(f);
            true
        }
    }
}

pub struct FfDecoder {
    #[cfg(have_ffmpeg)]
    f: *mut ff::Ff,
    codec: i32, // 0: VP9, 1: AV1
    q: VecDeque<Rc<Shot>>,
    #[cfg(have_ffmpeg)]
    extra: Vec<u8>,
    w: usize,
    h: usize,
    bad: u32,
}

impl FfDecoder {
    /// 0: VP9, 1: AV1
    pub fn new(codec: i32) -> FfDecoder {
        FfDecoder {
            #[cfg(have_ffmpeg)]
            f: std::ptr::null_mut(),
            #[cfg(have_ffmpeg)]
            extra: Vec::new(),
            codec,
            q: VecDeque::new(),
            w: 0,
            h: 0,
            bad: 0,
        }
    }
    /// Setup data the container gave (csd-0): av1C for AV1, ignored for VP9.
    #[cfg(have_ffmpeg)]
    pub fn config(&mut self, d: &[u8]) {
        if self.codec == 1 && self.f.is_null() && !d.is_empty() {
            self.extra = d.to_vec();
        }
    }
    #[cfg(not(have_ffmpeg))]
    pub fn config(&mut self, _d: &[u8]) {}
    #[cfg(have_ffmpeg)]
    fn ensure(&mut self) {
        if !self.f.is_null() {
            return;
        }
        let (p, n) = if self.extra.is_empty() { (std::ptr::null(), 0) } else { (self.extra.as_ptr(), self.extra.len() as i32) };
        self.f = unsafe { ff::ff_open(self.codec, p, n) };
    }
    /// Pull every picture the decoder has ready now.
    #[cfg(have_ffmpeg)]
    fn pull(&mut self) {
        if self.f.is_null() {
            return;
        }
        loop {
            let r = unsafe { ff::ff_recv(self.f) };
            if r == 0 {
                break;
            }
            if r < 0 {
                self.bad += 1;
                break;
            }
            let (mut w, mut h, mut pts) = (0 as std::os::raw::c_int, 0 as std::os::raw::c_int, 0i64);
            let p = unsafe { ff::ff_out(self.f, &mut w, &mut h, &mut pts) };
            if p.is_null() || w < 2 || h < 2 {
                continue;
            }
            let (w, h) = (w as usize, h as usize);
            let n = w * h * 3 / 2;
            let f = Rc::new(Frame { w, h, vu: false, crop: [0, 0, w, h], px: Px::new(n), pts, full: false, bt709: wide(w, h), key: true, done: std::cell::Cell::new(true), ..Default::default() });
            f.px.open(&*f);
            let data = unsafe { std::slice::from_raw_parts(p, n) };
            unsafe { std::ptr::copy_nonoverlapping(data.as_ptr(), f.px.as_ptr() as *mut u8, n); }
            self.w = w;
            self.h = h;
            self.q.push_back(f.shot());
        }
    }
    pub fn push(&mut self, d: &[u8], pts: i64) {
        #[cfg(have_ffmpeg)]
        {
            self.ensure();
            if self.f.is_null() {
                self.bad += 1;
                return;
            }
            let r = unsafe { ff::ff_push(self.f, d.as_ptr(), d.len() as i32, pts) };
            // -11: the decoder wants us to take pictures first; the next packet will come again
            if r < 0 && r != -11 {
                self.bad += 1;
            }
            self.pull();
        }
        #[cfg(not(have_ffmpeg))]
        {
            let _ = (d, pts);
            self.bad += 1;
        }
    }
    pub fn drain(&mut self) {
        #[cfg(have_ffmpeg)]
        {
            self.ensure();
            if !self.f.is_null() {
                unsafe { ff::ff_drain(self.f) };
                self.pull();
            }
        }
    }
    pub fn flush(&mut self) {
        #[cfg(have_ffmpeg)]
        {
            if !self.f.is_null() {
                unsafe { ff::ff_flush(self.f) };
            }
        }
        self.q.clear();
    }
    pub fn frame(&mut self) -> Option<Rc<Shot>> {
        self.q.pop_front()
    }
    pub fn size(&self) -> Option<(usize, usize, [usize; 4])> {
        if self.w > 0 && self.h > 0 {
            Some((self.w, self.h, [0, 0, self.w, self.h]))
        } else {
            None
        }
    }
    pub fn bad(&self) -> u32 {
        self.bad
    }
    pub fn due(&self) -> bool {
        false
    }
    pub fn work(&mut self, _n: usize) -> bool {
        true
    }
}

impl Drop for FfDecoder {
    fn drop(&mut self) {
        #[cfg(have_ffmpeg)]
        unsafe {
            if !self.f.is_null() {
                ff::ff_close(self.f);
            }
        }
    }
}

/// Is FFmpeg with decoders for VP9 and AV1 on board?
pub fn available() -> u32 {
    #[cfg(have_ffmpeg)]
    {
        if ff::available() {
            return 1;
        }
    }
    0
}

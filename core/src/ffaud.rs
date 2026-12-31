//! Decoders for sound on top of FFmpeg (core/ffshim/ffshim.c): Opus, AAC, AC-3, E-AC-3, DTS.
//! They come out as 16-bit PCM, at most two channels, at the rate of the stream.
#[cfg(have_ffmpeg)]
mod ff {
    use std::os::raw::{c_int, c_short};

    #[repr(C)]
    pub struct Ffa {
        _p: [u8; 0],
    }
    extern "C" {
        pub fn ff_aopen(codec: c_int, extra: *const u8, extra_n: c_int) -> *mut Ffa;
        pub fn ff_apush(f: *mut Ffa, d: *const u8, n: c_int) -> c_int;
        pub fn ff_adrain(f: *mut Ffa) -> c_int;
        pub fn ff_arecv(f: *mut Ffa) -> c_int;
        pub fn ff_apcm(f: *mut Ffa, n: *mut c_int, rate: *mut c_int, ch: *mut c_int) -> *const c_short;
        pub fn ff_aflush(f: *mut Ffa);
        pub fn ff_aclose(f: *mut Ffa);
    }
}

pub struct FfAudio {
    #[cfg(have_ffmpeg)]
    f: *mut ff::Ffa,
    rate: u32,
    ch: u32,
    ring: Vec<i16>,
    bad: u32,
}

impl FfAudio {
    /// 0: Opus, 1: AAC, 2: AC-3, 3: E-AC-3, 4: DTS.  `extra`: csd-0 of the container, if any.
    pub fn new(codec: i32, extra: &[u8]) -> Option<FfAudio> {
        #[cfg(have_ffmpeg)]
        {
            let (p, n) = if extra.is_empty() { (std::ptr::null(), 0) } else { (extra.as_ptr(), extra.len() as i32) };
            let f = unsafe { ff::ff_aopen(codec, p, n) };
            if f.is_null() {
                return None;
            }
            Some(FfAudio { f, rate: 0, ch: 0, ring: Vec::new(), bad: 0 })
        }
        #[cfg(not(have_ffmpeg))]
        {
            let _ = (codec, extra);
            None
        }
    }
    #[cfg(have_ffmpeg)]
    fn pull(&mut self) {
        loop {
            let r = unsafe { ff::ff_arecv(self.f) };
            if r == 0 {
                break;
            }
            if r < 0 {
                self.bad += 1;
                break;
            }
            let (mut n, mut rate, mut ch) = (0 as std::os::raw::c_int, 0 as std::os::raw::c_int, 0 as std::os::raw::c_int);
            let p = unsafe { ff::ff_apcm(self.f, &mut n, &mut rate, &mut ch) };
            if p.is_null() || n <= 0 || ch <= 0 {
                continue;
            }
            self.rate = rate as u32;
            self.ch = ch as u32;
            let data = unsafe { std::slice::from_raw_parts(p, (n * ch) as usize) };
            self.ring.extend_from_slice(data);
        }
    }
    /// Decode one packet; what comes out is taken with `take`.
    pub fn push(&mut self, p: &[u8]) {
        #[cfg(have_ffmpeg)]
        {
            let r = unsafe { ff::ff_apush(self.f, p.as_ptr(), p.len() as i32) };
            // -11: more sound has to be taken first; the next packet will come again
            if r < 0 && r != -11 {
                self.bad += 1;
            }
            self.pull();
            if std::env::var_os("FFA_LOG").is_some() {
                eprintln!("ffa: pkt {} -> ring {} ch {} rate {}", p.len(), self.ring.len(), self.ch, self.rate);
            }
        }
        #[cfg(not(have_ffmpeg))]
        {
            let _ = p;
            self.bad += 1;
        }
    }
    pub fn drain(&mut self) {
        #[cfg(have_ffmpeg)]
        {
            unsafe { ff::ff_adrain(self.f) };
            self.pull();
        }
    }
    /// All that is ready goes into `out`, which is emptied first.
    pub fn take(&mut self, out: &mut Vec<i16>) {
        out.clear();
        out.append(&mut self.ring);
    }
    pub fn rate(&self) -> u32 {
        self.rate
    }
    pub fn ch(&self) -> u32 {
        self.ch
    }
    pub fn reset(&mut self) {
        #[cfg(have_ffmpeg)]
        unsafe {
            ff::ff_aflush(self.f)
        };
        self.ring.clear();
    }
}

impl Drop for FfAudio {
    fn drop(&mut self) {
        #[cfg(have_ffmpeg)]
        unsafe {
            ff::ff_aclose(self.f)
        };
    }
}

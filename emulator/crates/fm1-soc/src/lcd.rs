//! ST7789-class 240×240 panel model (FM-1: SPI1 on PC9 CLK/PC10 DO/PC7 CS/
//! PC8 D/C, backlight PA2 — wiring per Felucca hal/fm1_lcd_hw.h, protocol
//! per src/lcd.c). Maintains an RGB565 framebuffer; `fm1-emu` dumps BMPs.

pub const W: usize = 240;
pub const H: usize = 240;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum Phase {
    /// Expecting a command byte (D/C low).
    Cmd,
    /// Collecting `need` remaining data bytes for the pending command.
    Arg { need: u32 },
    /// Writing pixel data into the window (0x2C RAMWR stream).
    Pixel,
}

pub struct Lcd {
    pub fb: Vec<u16>,
    window: (u16, u16, u16, u16),
    cursor: (u16, u16),
    phase: Phase,
    cmd: u8,
    arg: [u8; 4],
    arg_next: usize,
    pixel_hi: Option<u8>,
    pub frames: u64,
    pub revision: u32,
    pub inverted: bool,
    /// MADCTL (0x36) / COLMOD (0x3A) arguments as last written
    /// (Pocket AMP init: 0x60 / 0x55). Stored, not applied: rotation,
    /// mirroring, BGR order and non-16bpp pixel formats are
    /// UNVERIFIED -- the framebuffer is the panel as the Pocket AMP
    /// and FM-1 inits configure it, and a firmware changing MADCTL
    /// mid-run would not rotate here.
    pub madctl: u8,
    pub colmod: u8,
    /// pixels received since the last RAMWR (trace aid)
    pub pixels_in_window: u64,
    pub display_on: bool,
}

impl Default for Lcd {
    fn default() -> Self {
        Self::new()
    }
}

impl Lcd {
    pub fn new() -> Self {
        Self {
            fb: vec![0x0000; W * H],
            window: (0, 0, (W as u16).wrapping_sub(1), (H as u16).wrapping_sub(1)),
            cursor: (0, 0),
            phase: Phase::Cmd,
            cmd: 0,
            arg: [0; 4],
            arg_next: 0,
            pixel_hi: None,
            frames: 0,
            revision: 0,
            inverted: false,
            madctl: 0,
            colmod: 0,
            pixels_in_window: 0,
            display_on: false,
        }
    }

    /// One byte on the bus. `data` = D/C pin high.
    pub fn feed(&mut self, byte: u8, data: bool) {
        #[allow(unreachable_patterns)]
        match (self.phase, data) {
            (Phase::Cmd, false) => self.handle_cmd(byte),
            (Phase::Cmd, true) => self.pixel_byte(byte),
            (Phase::Arg { need }, true) => {
                if self.arg_next < 4 {
                    self.arg[self.arg_next] = byte;
                }
                self.arg_next += 1;
                if self.arg_next as u32 >= need {
                    self.take_args();
                    self.phase = Phase::Cmd;
                }
            }
            (Phase::Arg { .. }, false) => self.handle_cmd(byte),
            (Phase::Pixel, true) => self.pixel_byte(byte),
            (Phase::Pixel, false) => {
                self.phase = Phase::Cmd;
                self.handle_cmd(byte);
            }
        }
    }


    /// A DMA burst of bytes at one D/C level, as SPI1's CNT path
    /// delivers a frame (115200 bytes). Byte-for-byte the same
    /// state as `feed` per byte -- framebuffer, revision, frame
    /// count, cursor, a trailing half-pixel -- but pixel pairs are
    /// consumed a window row at a time instead of through the
    /// per-byte phase match. The equivalence is pinned by
    /// `feed_dma_matches_feed_byte_for_byte`.
    pub fn feed_dma(&mut self, bytes: &[u8], data: bool) {
        if !data || self.phase != Phase::Pixel {
            for &b in bytes {
                self.feed(b, data);
            }
            return;
        }
        let mut rest = bytes;
        if let Some(hi) = self.pixel_hi.take() {
            match rest.split_first() {
                Some((&lo, tail)) => {
                    self.push_pixel(((hi as u16) << 8) | lo as u16);
                    rest = tail;
                }
                None => {
                    self.pixel_hi = Some(hi);
                    return;
                }
            }
        }
        let (x0, y0, x1, y1) = self.window;
        if self.cursor.0 > x1 || self.cursor.1 > y1 {
            // a cursor outside its window (only a mid-stream window
            // change could leave one): the byte path, exactly
            for &b in rest {
                self.feed(b, true);
            }
            return;
        }
        if x0 > x1 || y0 > y1 {
            // push_pixel drops these whole: no pixels counted, the
            // cursor stands; only a trailing half-pixel is kept
            if rest.len() % 2 == 1 {
                self.pixel_hi = Some(rest[rest.len() - 1]);
            }
            return;
        }
        let mut pairs = rest.chunks_exact(2);
        let mut left = pairs.len();
        while left > 0 {
            let row_left = (x1 - self.cursor.0 + 1) as usize;
            let n = row_left.min(left);
            let row = self.cursor.1 as usize * W + self.cursor.0 as usize;
            for i in 0..n {
                let p = pairs.next().unwrap();
                let px = ((p[0] as u16) << 8) | p[1] as u16;
                if self.fb[row + i] != px {
                    self.fb[row + i] = px;
                    self.revision = self.revision.wrapping_add(1);
                }
            }
            self.pixels_in_window += n as u64;
            left -= n;
            if n == row_left {
                self.cursor.0 = x0;
                if self.cursor.1 >= y1 {
                    self.cursor.1 = y0;
                    self.frames += 1;
                } else {
                    self.cursor.1 = self.cursor.1.saturating_add(1);
                }
            } else {
                self.cursor.0 += n as u16;
            }
        }
        if let [b] = pairs.remainder() {
            self.pixel_hi = Some(*b);
        }
    }

    fn handle_cmd(&mut self, cmd: u8) {
        self.cmd = cmd;
        self.arg_next = 0;
        match cmd {
            0x2A | 0x2B => self.phase = Phase::Arg { need: 4 },
            0x36 | 0x3A => self.phase = Phase::Arg { need: 1 },
            0x2C => {
                if lcd_trace_on() {
                    eprintln!("lcd: RAMWR window {:?} (previous window received {} pixels)", self.window, self.pixels_in_window);
                }
                self.pixels_in_window = 0;
                self.cursor = (self.window.0, self.window.1);
                self.phase = Phase::Pixel;
                self.pixel_hi = None;
            }
            0x21 => self.inverted = true,
            0x22 => self.inverted = false,
            0x29 => self.display_on = true,
            0x28 => self.display_on = false,
            0x01 => {
                self.fb.fill(0x0000);
                self.revision = self.revision.wrapping_add(1);
                self.display_on = false;
                self.inverted = false;
                self.madctl = 0;
                self.colmod = 0;
                self.frames += 1;
            }
            _ => {}
        }
    }

    fn take_args(&mut self) {
        if lcd_trace_on() {
            eprintln!("lcd: cmd {:#04x} args {:02x?} (got {})", self.cmd, self.arg, self.arg_next);
        }
        match self.cmd {
            0x2A => {
                self.window.0 = u16::from_be_bytes([self.arg[0], self.arg[1]]);
                self.window.2 = u16::from_be_bytes([self.arg[2], self.arg[3]])
                    .min(W as u16 - 1);
            }
            0x2B => {
                self.window.1 = u16::from_be_bytes([self.arg[0], self.arg[1]]);
                self.window.3 = u16::from_be_bytes([self.arg[2], self.arg[3]])
                    .min(H as u16 - 1);
            }
            0x36 => self.madctl = self.arg[0],
            0x3A => self.colmod = self.arg[0],
            _ => {}
        }
    }

    fn push_pixel(&mut self, px: u16) {
        let (x0, y0, x1, y1) = self.window;
        if x0 > x1 || y0 > y1 {
            return;
        }
        self.pixels_in_window += 1;
        let (x, y) = (self.cursor.0 as usize, self.cursor.1 as usize);
        if x < W && y < H && self.fb[y * W + x] != px {
            self.fb[y * W + x] = px;
            self.revision = self.revision.wrapping_add(1);
        }
        // advance through the window
        if self.cursor.0 >= x1 {
            self.cursor.0 = x0;
            if self.cursor.1 >= y1 {
                self.cursor.1 = y0;
                self.frames += 1; // window complete
            } else {
                self.cursor.1 = self.cursor.1.saturating_add(1);
            }
        } else {
            self.cursor.0 = self.cursor.0.saturating_add(1);
        }
    }

    fn pixel_byte(&mut self, byte: u8) {
        match self.pixel_hi.take() {
            None => self.pixel_hi = Some(byte),
            Some(hi) => {
                let px = ((hi as u16) << 8) | byte as u16;
                self.push_pixel(px);
            }
        }
    }
}

/// Dump the framebuffer to a 24-bit BMP (RGB565 -> RGB888).
pub fn write_bmp(path: &str, fb: &[u16], inverted: bool) -> std::io::Result<()> {
    use std::io::Write;
    let w = W as u32;
    let h = H as u32;
    let row = (w * 3 + 3) & !3;
    let size = 54 + row * h;
    let f = std::io::BufWriter::new(std::fs::File::create(path)?);
    let mut f = f;
    f.write_all(b"BM")?;
    f.write_all(&size.to_le_bytes())?;
    f.write_all(&0u32.to_le_bytes())?;
    f.write_all(&54u32.to_le_bytes())?;
    f.write_all(&40u32.to_le_bytes())?;
    f.write_all(&w.to_le_bytes())?;
    f.write_all(&h.to_le_bytes())?;
    f.write_all(&1u16.to_le_bytes())?;
    f.write_all(&24u16.to_le_bytes())?;
    f.write_all(&0u32.to_le_bytes())?;
    f.write_all(&(row * h).to_le_bytes())?;
    f.write_all(&0u32.to_le_bytes())?;
    f.write_all(&0u32.to_le_bytes())?;
    f.write_all(&0u32.to_le_bytes())?;
    f.write_all(&0u32.to_le_bytes())?;
    let pad = [0u8; 3];
    let padlen = (W * 3) % 4;
    for y in (0..H).rev() {
        for x in 0..W {
            // INVON is the IPS panel's native mode (Felucca sends it in its
            // init sequence, the stock app too): the pixel data as written is
            // what the viewer sees, so no inversion is applied here.
            let _ = inverted;
            let rgb565 = fb[y * W + x];
            let r = ((((rgb565 >> 11) & 0x1f) as u32) * 255 / 31) as u8;
            let g = ((((rgb565 >> 5) & 0x3f) as u32) * 255 / 63) as u8;
            let b = (((rgb565 & 0x1f) as u32) * 255 / 31) as u8;
            f.write_all(&[b, g, r])?;
        }
        // rows are padded to a multiple of 4 bytes: 720 needs none
        f.write_all(&pad[..(4 - padlen) % 4])?;
    }
    Ok(())
}

fn lcd_trace_on() -> bool {
    static ON: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    *ON.get_or_init(|| std::env::var("FM1_LCD_TRACE").is_ok())
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn revision_tracks_partial_updates_and_reset() {
        let mut lcd = Lcd::new();
        lcd.feed(0x2c, false);
        lcd.feed(0x12, true);
        assert_eq!(lcd.revision, 0);
        lcd.feed(0x34, true);
        assert_eq!(lcd.revision, 1);
        assert_eq!(lcd.frames, 0); // a partial window must still reach the display
        lcd.feed(0x2c, false);
        lcd.feed(0x12, true);
        lcd.feed(0x34, true);
        assert_eq!(lcd.revision, 1); // identical redraw
        lcd.feed(0x01, false);
        assert_eq!(lcd.revision, 2);
        assert_eq!(lcd.fb[0], 0);
    }


    #[test]
    fn feed_dma_matches_feed_byte_for_byte() {
        // deterministic pseudo-random streams over several windows,
        // chunked at awkward sizes, with command bytes interleaved:
        // the DMA path must land exactly where per-byte feed lands
        let mut state = 0x9e37_79b9_7f4a_7c15u64;
        let mut next = move || {
            state ^= state << 13;
            state ^= state >> 7;
            state ^= state << 17;
            (state >> 32) as u8
        };
        for (x0, x1, y0, y1) in [(0u16, 239u16, 0u16, 239u16), (10, 50, 40, 90),
                                  (0, 0, 0, 0), (200, 100, 0, 10), (5, 239, 200, 239)] {
            let (mut a, mut b) = (Lcd::new(), Lcd::new());
            for lcd in [&mut a, &mut b] {
                window(lcd, x0, x1, y0, y1);
                lcd.feed(0x2c, false);
            }
            let stream: Vec<u8> = (0..70_001).map(|_| next()).collect();
            for &byte in &stream {
                a.feed(byte, true);
            }
            let mut i = 0;
            while i < stream.len() {
                let n = [1usize, 3, 64, 481, 4096][(i / 7) % 5].min(stream.len() - i);
                b.feed_dma(&stream[i..i + n], true);
                i += n;
            }
            // a command + a short burst after it, both ways
            for lcd in [&mut a, &mut b] {
                lcd.feed(0x21, false);
                lcd.feed(0x2c, false);
            }
            for &byte in &stream[..999] {
                a.feed(byte, true);
            }
            b.feed_dma(&stream[..999], true);
            assert_eq!(a.fb, b.fb, "window {x0}..{x1} {y0}..{y1}");
            assert_eq!((a.frames, a.revision, a.pixels_in_window, a.cursor, a.pixel_hi),
                       (b.frames, b.revision, b.pixels_in_window, b.cursor, b.pixel_hi),
                       "window {x0}..{x1} {y0}..{y1}");
        }
    }

    fn window(lcd: &mut Lcd, x0: u16, x1: u16, y0: u16, y1: u16) {
        for (cmd, a, b) in [(0x2a, x0, x1), (0x2b, y0, y1)] {
            lcd.feed(cmd, false);
            for v in [a, b] {
                lcd.feed((v >> 8) as u8, true);
                lcd.feed(v as u8, true);
            }
        }
    }

    fn pixels(lcd: &mut Lcd, px: &[u16]) {
        lcd.feed(0x2c, false);
        for &p in px {
            lcd.feed((p >> 8) as u8, true);
            lcd.feed(p as u8, true);
        }
    }

    #[test]
    fn bmp_is_24bit_bottom_up_bgr_with_565_scaling() {
        let mut fb = vec![0u16; W * H];
        fb[0] = 0xf800;              // top-left: pure red
        fb[W - 1] = 0x07e0;          // top-right: pure green
        fb[(H - 1) * W] = 0x001f;    // bottom-left: pure blue
        fb[(H - 1) * W + 1] = 0x8410; // mid grey-ish: r16 g32 b16
        let path = std::env::temp_dir().join(format!("fm1-bmp-{}.bmp", std::process::id()));
        write_bmp(path.to_str().unwrap(), &fb, false).unwrap();
        let b = std::fs::read(&path).unwrap();
        // INVON is native: the inverted flag must not change a byte
        write_bmp(path.to_str().unwrap(), &fb, true).unwrap();
        assert_eq!(std::fs::read(&path).unwrap(), b);
        let _ = std::fs::remove_file(&path);
        assert_eq!(&b[0..2], b"BM");
        let u32at = |o: usize| u32::from_le_bytes(b[o..o + 4].try_into().unwrap());
        assert_eq!(u32at(2) as usize, b.len(), "file size field");
        assert_eq!(u32at(10), 54, "pixel offset");
        assert_eq!(u32at(14), 40, "BITMAPINFOHEADER");
        assert_eq!(u32at(18), W as u32);
        assert_eq!(u32at(22), H as u32, "positive height = bottom-up");
        assert_eq!(u16::from_le_bytes(b[26..28].try_into().unwrap()), 1);
        assert_eq!(u16::from_le_bytes(b[28..30].try_into().unwrap()), 24);
        assert_eq!(u32at(30), 0, "BI_RGB");
        assert_eq!(u32at(34) as usize, W * 3 * H, "image size, no row pad at 720");
        assert_eq!(b.len(), 54 + W * 3 * H);
        // first stored row is the framebuffer's bottom row, BGR order
        assert_eq!(&b[54..57], &[255, 0, 0], "bottom-left blue");
        assert_eq!(&b[57..60], &[131, 129, 131], "16/31, 32/63 scaled");
        // last stored row is the top row
        let top = 54 + (H - 1) * W * 3;
        assert_eq!(&b[top..top + 3], &[0, 0, 255], "top-left red");
        assert_eq!(&b[top + (W - 1) * 3..top + W * 3], &[0, 255, 0], "top-right green");
    }

    #[test]
    fn window_wrap_counts_frames_and_partial_windows_do_not() {
        let mut lcd = Lcd::new();
        window(&mut lcd, 0, 1, 0, 1); // 2x2
        pixels(&mut lcd, &[0x1111, 0x2222, 0x3333]);
        assert_eq!(lcd.frames, 0, "3 of 4 pixels: no frame yet");
        assert_eq!((lcd.fb[0], lcd.fb[1], lcd.fb[W]), (0x1111, 0x2222, 0x3333));
        pixels(&mut lcd, &[0x4444, 0x5555, 0x6666, 0x7777]);
        assert_eq!(lcd.frames, 1, "the second RAMWR wraps the window once");
        assert_eq!(lcd.fb[0], 0x4444, "wrapped to the window origin");
        assert_eq!(lcd.pixels_in_window, 4);
    }

    #[test]
    fn offset_and_invalid_windows_are_safe() {
        let mut lcd = Lcd::new();
        // a RASET-style offset window (Pocket AMP init: 40..279): the
        // end clamps to the panel, rows land at their offset
        window(&mut lcd, 0, 239, 40, 279);
        pixels(&mut lcd, &[0x7777]);
        assert_eq!(lcd.fb[40 * W], 0x7777);
        assert_eq!(lcd.fb[0], 0, "nothing above the window");
        // an inverted window draws nothing and counts no frame
        window(&mut lcd, 10, 5, 0, 0);
        let frames = lcd.frames;
        pixels(&mut lcd, &[0x9999; 8]);
        assert_eq!(lcd.frames, frames);
        assert_eq!(lcd.fb[10], 0);
    }

    #[test]
    fn madctl_and_colmod_are_stored_not_applied() {
        let mut lcd = Lcd::new();
        // the Pocket AMP init values
        lcd.feed(0x36, false); lcd.feed(0x60, true);
        lcd.feed(0x3a, false); lcd.feed(0x55, true);
        assert_eq!((lcd.madctl, lcd.colmod), (0x60, 0x55));
        // a partial update still lands where the window says
        window(&mut lcd, 5, 5, 7, 7);
        pixels(&mut lcd, &[0xabcd]);
        assert_eq!(lcd.fb[7 * W + 5], 0xabcd);
        assert_eq!(lcd.revision, 1, "partial update bumps the revision");
        // SWRESET clears the stored config with the rest
        lcd.feed(0x01, false);
        assert_eq!((lcd.madctl, lcd.colmod), (0, 0));
    }

    #[test]
    fn a_command_interrupts_args_and_a_dangling_byte_is_dropped() {
        let mut lcd = Lcd::new();
        window(&mut lcd, 0, 0, 0, 0);
        // CASET started, then DISPON instead of its args: the command
        // wins, the half-fed window is not applied
        lcd.feed(0x2a, false);
        lcd.feed(0, true);
        lcd.feed(5, true);
        lcd.feed(0x29, false);
        assert!(lcd.display_on);
        pixels(&mut lcd, &[0x1234]);
        assert_eq!(lcd.fb[0], 0x1234, "still the 1x1 window at the origin");
        // one dangling pixel byte, then a fresh RAMWR: pairing restarts
        lcd.feed(0x2c, false);
        lcd.feed(0xab, true);
        pixels(&mut lcd, &[0x5678]);
        assert_eq!(lcd.fb[0], 0x5678, "not 0xab56: the dangling byte is dropped");
        // INVON/INVOFF and DISPOFF track the panel state
        lcd.feed(0x21, false);
        assert!(lcd.inverted);
        lcd.feed(0x22, false);
        assert!(!lcd.inverted);
        lcd.feed(0x28, false);
        assert!(!lcd.display_on);
    }
}

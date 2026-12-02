// Minimal pure-Rust RFC 1952 (gzip) + RFC 1951 (DEFLATE) decompressor (zero external crates).

struct BitReader<'a> {
    data: &'a [u8],
    pos: usize,
    buf: u32,
    cnt: u32,
}

impl<'a> BitReader<'a> {
    fn new(data: &'a [u8], pos: usize) -> Self {
        Self { data, pos, buf: 0, cnt: 0 }
    }
    fn bits(&mut self, n: u32) -> Option<u32> {
        while self.cnt < n {
            if self.pos >= self.data.len() {
                return None;
            }
            self.buf |= (self.data[self.pos] as u32) << self.cnt;
            self.pos += 1;
            self.cnt += 8;
        }
        let v = self.buf & ((1u32 << n) - 1);
        self.buf >>= n;
        self.cnt -= n;
        Some(v)
    }
    fn align(&mut self) {
        self.buf = 0;
        self.cnt = 0;
    }
}

struct Huff {
    count: [u16; 16],
    sym: [u16; 288],
}

impl Huff {
    fn build(lens: &[u8]) -> Option<Self> {
        let mut h = Self { count: [0; 16], sym: [0; 288] };
        for &l in lens {
            if l > 15 {
                return None;
            }
            if l > 0 {
                h.count[l as usize] += 1;
            }
        }
        let mut offs = [0u16; 16];
        let mut sum = 0u16;
        for i in 1..16 {
            offs[i] = sum;
            sum = sum.checked_add(h.count[i])?;
        }
        if sum as usize > h.sym.len() {
            return None;
        }
        for (i, &l) in lens.iter().enumerate() {
            if l > 0 {
                let idx = offs[l as usize] as usize;
                h.sym[idx] = i as u16;
                offs[l as usize] += 1;
            }
        }
        Some(h)
    }
    fn decode(&self, br: &mut BitReader<'_>) -> Option<u16> {
        let mut code = 0i32;
        let mut first = 0i32;
        let mut idx = 0i32;
        for len in 1..16 {
            code |= br.bits(1)? as i32;
            let c = self.count[len] as i32;
            if code - c < first {
                return Some(self.sym[(idx + (code - first)) as usize]);
            }
            idx += c;
            first = (first + c) << 1;
            code <<= 1;
        }
        None
    }
}

pub fn gunzip(src: &[u8]) -> Option<Vec<u8>> {
    if src.len() < 18 || src[0] != 0x1F || src[1] != 0x8B || src[2] != 8 {
        return None;
    }
    let flg = src[3];
    let mut p = 10usize;
    if (flg & 4) != 0 {
        if p + 2 > src.len() { return None; }
        let xl = (src[p] as usize) | ((src[p + 1] as usize) << 8);
        p += 2 + xl;
    }
    if (flg & 8) != 0 {
        while p < src.len() && src[p] != 0 { p += 1; }
        p += 1;
    }
    if (flg & 16) != 0 {
        while p < src.len() && src[p] != 0 { p += 1; }
        p += 1;
    }
    if (flg & 2) != 0 {
        p += 2;
    }
    if p + 8 > src.len() {
        return None;
    }

    let isize = u32::from_le_bytes([
        src[src.len() - 4], src[src.len() - 3], src[src.len() - 2], src[src.len() - 1],
    ]) as usize;
    let mut out = Vec::with_capacity(isize.min(4 * 1024 * 1024));
    let mut br = BitReader::new(&src[..src.len() - 8], p);

    static LBASE: [u16; 29] = [
        3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258,
    ];
    static LEXT: [u8; 29] = [
        0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0,
    ];
    static DBASE: [u16; 30] = [
        1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,
        1025,1537,2049,3073,4097,6145,8193,12289,16385,24577,
    ];
    static DEXT: [u8; 30] = [
        0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13,
    ];
    static ORD: [usize; 19] = [16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15];

    loop {
        let bfinal = br.bits(1)?;
        let btype = br.bits(2)?;
        if btype == 0 {
            br.align();
            if br.pos + 4 > br.data.len() { return None; }
            let blen = (br.data[br.pos] as usize) | ((br.data[br.pos + 1] as usize) << 8);
            let nlen = (br.data[br.pos + 2] as usize) | ((br.data[br.pos + 3] as usize) << 8);
            br.pos += 4;
            if (blen ^ 0xFFFF) != nlen || br.pos + blen > br.data.len() { return None; }
            out.extend_from_slice(&br.data[br.pos..br.pos + blen]);
            br.pos += blen;
        } else if btype == 1 || btype == 2 {
            let (lt, dt) = if btype == 1 {
                let mut ll = [0u8; 288];
                for i in 0..144 { ll[i] = 8; }
                for i in 144..256 { ll[i] = 9; }
                for i in 256..280 { ll[i] = 7; }
                for i in 280..288 { ll[i] = 8; }
                let dl = [5u8; 32];
                (Huff::build(&ll)?, Huff::build(&dl)?)
            } else {
                let hlit = br.bits(5)? as usize + 257;
                let hdist = br.bits(5)? as usize + 1;
                let hclen = br.bits(4)? as usize + 4;
                if hlit > 286 || hdist > 30 { return None; }
                let mut cl = [0u8; 19];
                for i in 0..hclen {
                    cl[ORD[i]] = br.bits(3)? as u8;
                }
                let ct = Huff::build(&cl)?;
                let mut lens = [0u8; 320];
                let mut i = 0usize;
                while i < hlit + hdist {
                    let s = ct.decode(&mut br)? as usize;
                    if s < 16 {
                        lens[i] = s as u8;
                        i += 1;
                    } else if s == 16 {
                        if i == 0 { return None; }
                        let rep = br.bits(2)? as usize + 3;
                        let prev = lens[i - 1];
                        if i + rep > hlit + hdist { return None; }
                        for _ in 0..rep { lens[i] = prev; i += 1; }
                    } else if s == 17 {
                        let rep = br.bits(3)? as usize + 3;
                        if i + rep > hlit + hdist { return None; }
                        for _ in 0..rep { lens[i] = 0; i += 1; }
                    } else if s == 18 {
                        let rep = br.bits(7)? as usize + 11;
                        if i + rep > hlit + hdist { return None; }
                        for _ in 0..rep { lens[i] = 0; i += 1; }
                    } else {
                        return None;
                    }
                }
                (Huff::build(&lens[..hlit])?, Huff::build(&lens[hlit..hlit + hdist])?)
            };

            loop {
                let s = lt.decode(&mut br)? as usize;
                if s < 256 {
                    out.push(s as u8);
                } else if s == 256 {
                    break;
                } else {
                    let li = s.checked_sub(257)?;
                    if li >= 29 { return None; }
                    let mlen = LBASE[li] as usize + br.bits(LEXT[li] as u32)? as usize;
                    let di = dt.decode(&mut br)? as usize;
                    if di >= 30 { return None; }
                    let dist = DBASE[di] as usize + br.bits(DEXT[di] as u32)? as usize;
                    if dist == 0 || dist > out.len() { return None; }
                    for _ in 0..mlen {
                        let b = out[out.len() - dist];
                        out.push(b);
                    }
                }
            }
        } else {
            return None;
        }
        if bfinal != 0 {
            break;
        }
    }
    Some(out)
}

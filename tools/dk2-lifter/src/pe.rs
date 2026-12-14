use std::collections::BTreeMap;

#[derive(Debug, Clone)]
pub struct PeSection {
    pub name: String,
    pub rva: u32,
    pub va: u32,
    pub vsize: u32,
    pub raw_ptr: u32,
    pub raw_size: u32,
    pub flags: u32,
}

impl PeSection {
    pub fn is_executable(&self) -> bool {
        (self.flags & 0x2000_0000) != 0
    }

    pub fn contains_va(&self, va: u32) -> bool {
        va >= self.va && va < self.va.saturating_add(self.vsize.max(self.raw_size))
    }
}

#[derive(Debug, Clone)]
pub struct PeImport {
    pub dll: String,
    pub name: String,
    pub ordinal: Option<u16>,
    pub iat_va: u32,
}

pub struct PeImage {
    pub raw: Vec<u8>,
    pub image_base: u32,
    pub entry_va: u32,
    #[allow(dead_code)]
    pub size_of_image: u32,
    pub sections: Vec<PeSection>,
    pub imports: Vec<PeImport>,
    pub iat_map: BTreeMap<u32, PeImport>,
}

fn read_u16_le(buf: &[u8], off: usize) -> Option<u16> {
    let b = buf.get(off..off + 2)?;
    Some(u16::from_le_bytes([b[0], b[1]]))
}

fn read_u32_le(buf: &[u8], off: usize) -> Option<u32> {
    let b = buf.get(off..off + 4)?;
    Some(u32::from_le_bytes([b[0], b[1], b[2], b[3]]))
}

impl PeImage {
    pub fn parse(raw: Vec<u8>) -> Result<Self, String> {
        if raw.len() < 0x40 || &raw[0..2] != b"MZ" {
            return Err("Not a valid MZ/PE file".into());
        }
        let pe_off = read_u32_le(&raw, 0x3C).ok_or("Missing PE offset")? as usize;
        if raw.get(pe_off..pe_off + 4) != Some(b"PE\0\0") {
            return Err("Missing PE\\0\\0 signature".into());
        }
        let machine = read_u16_le(&raw, pe_off + 4).ok_or("Missing machine")?;
        if machine != 0x014C {
            return Err(format!("Unsupported machine 0x{machine:04x}, expected i386 (0x014c)"));
        }
        let num_sections = read_u16_le(&raw, pe_off + 6).ok_or("Missing num_sections")? as usize;
        let opt_size = read_u16_le(&raw, pe_off + 20).ok_or("Missing opt_size")? as usize;
        let opt_off = pe_off + 24;
        let magic = read_u16_le(&raw, opt_off).ok_or("Missing optional magic")?;
        if magic != 0x010B {
            return Err(format!("Expected PE32 (0x010b), got 0x{magic:04x}"));
        }
        let entry_rva = read_u32_le(&raw, opt_off + 16).ok_or("Missing entry RVA")?;
        let image_base = read_u32_le(&raw, opt_off + 28).ok_or("Missing image base")?;
        let size_of_image = read_u32_le(&raw, opt_off + 56).ok_or("Missing size of image")?;
        let num_rvas = read_u32_le(&raw, opt_off + 92).ok_or("Missing num data dirs")? as usize;
        let import_dir_rva = if num_rvas > 1 {
            read_u32_le(&raw, opt_off + 96 + 8).unwrap_or(0)
        } else {
            0
        };

        let sec_off = opt_off + opt_size;
        let mut sections = Vec::with_capacity(num_sections);
        for i in 0..num_sections {
            let s = sec_off + i * 40;
            if s + 40 > raw.len() {
                return Err("Truncated section header".into());
            }
            let name_bytes = &raw[s..s + 8];
            let name = String::from_utf8_lossy(
                &name_bytes[..name_bytes.iter().position(|&b| b == 0).unwrap_or(8)],
            )
            .into_owned();
            let vsize = read_u32_le(&raw, s + 8).unwrap();
            let rva = read_u32_le(&raw, s + 12).unwrap();
            let raw_size = read_u32_le(&raw, s + 16).unwrap();
            let raw_ptr = read_u32_le(&raw, s + 20).unwrap();
            let flags = read_u32_le(&raw, s + 36).unwrap();
            sections.push(PeSection {
                name,
                rva,
                va: image_base.wrapping_add(rva),
                vsize,
                raw_ptr,
                raw_size,
                flags,
            });
        }

        let mut img = Self {
            raw,
            image_base,
            entry_va: image_base.wrapping_add(entry_rva),
            size_of_image,
            sections,
            imports: Vec::new(),
            iat_map: BTreeMap::new(),
        };

        if import_dir_rva != 0 {
            img.parse_imports(import_dir_rva);
        }

        Ok(img)
    }

    pub fn rva_to_file_offset(&self, rva: u32) -> Option<usize> {
        for sec in &self.sections {
            let end = sec.rva.saturating_add(sec.raw_size);
            if rva >= sec.rva && rva < end {
                return Some((sec.raw_ptr + (rva - sec.rva)) as usize);
            }
        }
        None
    }

    pub fn va_to_file_offset(&self, va: u32) -> Option<usize> {
        let rva = va.checked_sub(self.image_base)?;
        self.rva_to_file_offset(rva)
    }

    pub fn read_cstr_rva(&self, rva: u32) -> Option<String> {
        let off = self.rva_to_file_offset(rva)?;
        let tail = self.raw.get(off..)?;
        let len = tail.iter().position(|&b| b == 0).unwrap_or(tail.len().min(256));
        Some(String::from_utf8_lossy(&tail[..len]).into_owned())
    }

    pub fn slice_va(&self, va: u32, max_len: usize) -> Option<&[u8]> {
        let off = self.va_to_file_offset(va)?;
        let end = (off + max_len).min(self.raw.len());
        self.raw.get(off..end)
    }

    pub fn va_is_executable(&self, va: u32) -> bool {
        self.sections
            .iter()
            .any(|s| s.is_executable() && s.contains_va(va))
    }

    fn parse_imports(&mut self, import_dir_rva: u32) {
        let mut desc_rva = import_dir_rva;
        loop {
            let Some(off) = self.rva_to_file_offset(desc_rva) else {
                break;
            };
            let Some(orig_first_thunk) = read_u32_le(&self.raw, off) else {
                break;
            };
            let Some(name_rva) = read_u32_le(&self.raw, off + 12) else {
                break;
            };
            let Some(first_thunk) = read_u32_le(&self.raw, off + 16) else {
                break;
            };
            if orig_first_thunk == 0 && name_rva == 0 && first_thunk == 0 {
                break;
            }
            let dll = self.read_cstr_rva(name_rva).unwrap_or_default();
            let lookup_rva = if orig_first_thunk != 0 {
                orig_first_thunk
            } else {
                first_thunk
            };
            let mut idx = 0u32;
            loop {
                let Some(thunk_off) = self.rva_to_file_offset(lookup_rva + idx * 4) else {
                    break;
                };
                let Some(entry) = read_u32_le(&self.raw, thunk_off) else {
                    break;
                };
                if entry == 0 {
                    break;
                }
                let iat_va = self.image_base.wrapping_add(first_thunk + idx * 4);
                let (name, ordinal) = if (entry & 0x8000_0000) != 0 {
                    let ord = (entry & 0xFFFF) as u16;
                    (format!("ord_{ord}"), Some(ord))
                } else {
                    let sym = self.read_cstr_rva(entry + 2).unwrap_or_default();
                    (sym, None)
                };
                let imp = PeImport {
                    dll: dll.clone(),
                    name,
                    ordinal,
                    iat_va,
                };
                self.iat_map.insert(iat_va, imp.clone());
                self.imports.push(imp);
                idx += 1;
            }
            desc_rva += 20;
        }
    }
}

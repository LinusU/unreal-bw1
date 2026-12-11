//! Minimal client for `drydock serve --stdio` (line-delimited JSON requests). The
//! game translated by Theseus serves the same requests with `serve --stdio`.

use anyhow::{Context, Result, anyhow, bail};
use serde_json::{Value, json};
use std::io::{BufRead, BufReader, Write};
use std::path::Path;
use std::process::{Child, ChildStdin, ChildStdout, Command, Stdio};

pub struct Drydock {
    child: Child,
    stdin: ChildStdin,
    stdout: BufReader<ChildStdout>,
    next_id: u64,
    line: String,
    /// The server's file name, for errors.
    name: String,
    /// Bytes returned by `memory.read` so far (each one is sent as two hex digits).
    pub bytes_read: u64,
}

impl Drydock {
    pub fn spawn(binary: &Path) -> Result<Self> {
        let mut child = Command::new(binary)
            .args(["serve", "--stdio"])
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .stderr(Stdio::null())
            .spawn()
            .with_context(|| format!("starting {}", binary.display()))?;
        let stdin = child.stdin.take().unwrap();
        let stdout = BufReader::new(child.stdout.take().unwrap());
        let name = binary.file_name().map_or_else(|| "drydock".into(), |n| n.to_string_lossy().into_owned());
        Ok(Self { child, stdin, stdout, next_id: 1, line: String::new(), name, bytes_read: 0 })
    }

    pub fn call(&mut self, method: &str, params: Value) -> Result<Value> {
        let id = self.next_id;
        self.next_id += 1;
        let req = json!({ "id": id, "method": method, "params": params });
        writeln!(self.stdin, "{req}")?;
        self.stdin.flush()?;
        self.line.clear();
        if self.stdout.read_line(&mut self.line)? == 0 {
            bail!("{} exited", self.name);
        }
        let mut resp: Value = serde_json::from_str(&self.line).with_context(|| format!("{} reply is not JSON", self.name))?;
        if let Some(err) = resp.get("error") {
            return Err(anyhow!("{} {method}: {err}", self.name));
        }
        Ok(resp["result"].take())
    }

    pub fn read(&mut self, addr: u32, len: usize) -> Result<Vec<u8>> {
        let r = self.call("memory.read", json!({ "addr": addr, "len": len }))?;
        let hex = r["hex"].as_str().context("memory.read: no hex")?;
        self.bytes_read += hex.len() as u64 / 2;
        decode_hex(hex)
    }

    pub fn read_u32(&mut self, addr: u32) -> Result<u32> {
        Ok(u32::from_le_bytes(self.read(addr, 4)?[..4].try_into().unwrap()))
    }
}

impl Drop for Drydock {
    fn drop(&mut self) {
        let _ = writeln!(self.stdin, r#"{{"id":0,"method":"shutdown"}}"#);
        let _ = self.stdin.flush();
        let _ = self.child.wait();
    }
}

fn decode_hex(s: &str) -> Result<Vec<u8>> {
    let b = s.as_bytes();
    if b.len() % 2 != 0 {
        bail!("odd hex length");
    }
    let nib = |c: u8| -> Result<u8> {
        Ok(match c {
            b'0'..=b'9' => c - b'0',
            b'a'..=b'f' => c - b'a' + 10,
            b'A'..=b'F' => c - b'A' + 10,
            _ => bail!("bad hex digit"),
        })
    };
    b.chunks(2).map(|p| Ok(nib(p[0])? << 4 | nib(p[1])?)).collect()
}


/// Standard base64 (with or without padding).
pub fn decode_base64(s: &str) -> Result<Vec<u8>> {
    let mut out = Vec::with_capacity(s.len() * 3 / 4);
    let (mut acc, mut bits) = (0u32, 0u32);
    for c in s.bytes() {
        let v = match c {
            b'A'..=b'Z' => c - b'A',
            b'a'..=b'z' => c - b'a' + 26,
            b'0'..=b'9' => c - b'0' + 52,
            b'+' => 62,
            b'/' => 63,
            b'=' | b'\n' | b'\r' => continue,
            _ => bail!("bad base64 character"),
        };
        acc = (acc << 6) | v as u32;
        bits += 6;
        if bits >= 8 {
            bits -= 8;
            out.push((acc >> bits) as u8);
        }
    }
    Ok(out)
}

#[cfg(test)]
mod tests {
    #[test]
    fn base64_round_trip() {
        assert_eq!(super::decode_base64("aGVsbG8=").unwrap(), b"hello");
        assert_eq!(super::decode_base64("aGk").unwrap(), b"hi");
    }
}

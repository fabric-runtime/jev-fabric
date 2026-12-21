// Synchronous FFI bridge to Rust `libjev_oracle` so native `gdp-wired` laws
// (`laws/*.ts`) hold every proven rule step-for-step against Rust `jev-core`
// and `jev-fabric`.

import {dlopen, FFIType, ptr, toArrayBuffer} from 'bun:ffi'
import {existsSync} from 'node:fs'
import {resolve} from 'node:path'

type OracleFns = {
  jev_oracle_call: (buf: number, len: number, outLen: number) => number
  jev_oracle_free: (buf: number, len: number) => void
}

let loaded: OracleFns | undefined
const decoder = new TextDecoder('utf-8')
const outLenBuf = new BigUint64Array(1)

function lib(): OracleFns {
  if (loaded) return loaded
  const file =
    process.platform === 'win32'
      ? 'jev_oracle.dll'
      : process.platform === 'darwin'
        ? 'libjev_oracle.dylib'
        : 'libjev_oracle.so'
  const candidates = [
    process.env.JEV_ORACLE_LIB,
    resolve(import.meta.dir, `../build/rust/${file}`),
    resolve(import.meta.dir, `../target/release/${file}`),
    resolve(import.meta.dir, `../target/debug/${file}`),
  ].filter((p): p is string => Boolean(p))
  const found = candidates.find((p) => existsSync(p))
  if (!found) {
    throw new Error(`${file} not found; run \`bun run build:rust\``)
  }
  const {symbols} = dlopen(found, {
    jev_oracle_call: {args: [FFIType.ptr, FFIType.u64, FFIType.ptr], returns: FFIType.ptr},
    jev_oracle_free: {args: [FFIType.ptr, FFIType.u64], returns: FFIType.void},
  })
  loaded = symbols as unknown as OracleFns
  return loaded
}

export function rustCall<T = any>(req: Record<string, unknown>): T {
  const bytes = Buffer.from(JSON.stringify(req), 'utf8')
  outLenBuf[0] = 0n
  const fns = lib()
  const resPtr = fns.jev_oracle_call(ptr(bytes), bytes.length, ptr(outLenBuf))
  const len = Number(outLenBuf[0])
  try {
    const view = new Uint8Array(toArrayBuffer(resPtr as never, 0, len))
    return JSON.parse(decoder.decode(view)) as T
  } finally {
    fns.jev_oracle_free(resPtr, len)
  }
}

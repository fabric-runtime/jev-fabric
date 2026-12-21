#![no_std]
//! Pure policy core for `jev-fabric`.
//!
//! Enforcing `#![no_std]` at the crate boundary makes it a compile-time
//! impossibility for any policy module to perform IO, read clocks or
//! environment variables, or touch OS handles — replacing `src/purity.test.ts`.

extern crate alloc;

pub mod cli;
pub mod codec;
pub mod decision;
pub mod jev_client;
pub mod jev_core;
pub mod jev_http;
pub mod jobs;
pub mod monitor;
pub mod print;
pub mod report;
pub mod result;
pub mod serve;
pub mod spool;
pub mod store;
pub mod streams;
pub mod text;
pub mod time;
pub mod wire;

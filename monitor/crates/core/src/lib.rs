// SPDX-License-Identifier: AGPL-3.0-only

//! Portable `#![no_std]` + `alloc` core for `ahk-mcp-monitor`.
//!
//! Owns JSON parsing/serialization, MCP JSON-RPC 2.0 framing, config loading
//! with secret redaction, the VST patchbay graph model & deterministic layout,
//! embedded bitmap typography, antialiased software rasterizer (LED semaphores,
//! metallic jacks, segmented VU meters, Bezier catenary patch cables),
//! hit-testing, and 24-bit BMP export.

#![no_std]

extern crate alloc;

pub mod config;
pub mod font;
pub mod hit;
pub mod json;
pub mod mcp;
pub mod model;
pub mod placement;
pub mod raster;
pub mod render;
pub mod sha256;
pub mod theme;

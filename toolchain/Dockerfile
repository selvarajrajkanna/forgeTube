# Cross toolchain for Samsung Tizen 10 TVs (armv7l, softfp ABI, GCC 12 for C++20, Rust nightly-2026-12-22, glibc 2.36).
# Also builds for the x86 (TV 7-9) and x86_64 (TV 10) emulators.
FROM debian:bookworm

ENV RUSTUP_HOME=/usr/local/rustup \
    CARGO_HOME=/usr/local/cargo \
    PATH=/usr/local/cargo/bin:$PATH

RUN apt-get update \
 && apt-get install -y --no-install-recommends \
      ca-certificates curl g++-arm-linux-gnueabi g++-i686-linux-gnu g++ cmake make file python3 \
 && curl -fsSL https://sh.rustup.rs | sh -s -- -y --profile minimal --default-toolchain nightly-2026-12-22 --component rust-src --no-modify-path \
 && rustup target add armv7-unknown-linux-gnueabi i686-unknown-linux-gnu \
 && chmod -R a+rX /usr/local/rustup /usr/local/cargo \
 && rm -rf /var/lib/apt/lists/*

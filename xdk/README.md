# XDK library signatures

`4831/signatures.toml` and `5849/signatures.toml` come from TGP482's
[XboxXBE-Recomp](https://github.com/TGP482/XboxXBE-Recomp) SDK (MIT licence, see
`LICENSE-XboxXBE-Recomp`). They hold lengths and hashes of the Xbox libraries' functions with
addresses masked, never library code. The studio's `src/xdksig.rs` is a Rust port of the SDK's
`xbe_symbols` scan that uses them to name Direct3D, DirectSound, XAPI and other library functions in
games built with those XDK versions.

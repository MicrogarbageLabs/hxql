# Monocypher 4.0.3, vendored

hxql's cipher (`src/hxq_crypto.c`: ChaCha20, HChaCha20, Poly1305, the
comparison and wiping) is Monocypher's, the one exception to hxql's rule of
no third-party code. Taken under its CC0 option (see `LICENCE.md`).

* Source: https://monocypher.org/download/monocypher-4.0.3.tar.gz, SHA-512
  `40904ada5c7ee4f7741733e38b69a30a4b0561cbffba5ffe7c2dce16136d540251ec0d9056ff606510d3b5b708fb8a40db7e0870d4a0b2dc17ba2bfb880f8965`
  (the same as Yocto's `meta-oe` recipe pins).
* Changed only by its own `change-prefix.sh hxq__mc`, which renames every
  `crypto_` to `hxq__mc_` (so it never clashes with a program's own
  Monocypher). Monocypher's test suite passes on the renamed copy.
* `monocypher.c` and `monocypher.h` are `src/` of the release, nothing
  else; the optional part (`src/optional`) is not used.

To check: unpack the release, run `sh change-prefix.sh hxq__mc`, and
compare `src/monocypher.c` and `src/monocypher.h` with these. (The script
ends with an error about a file of `tests/externals`, which the release
does not have; `src/` is renamed by then.) Last checked 2026-12-31: the
same, byte for byte.

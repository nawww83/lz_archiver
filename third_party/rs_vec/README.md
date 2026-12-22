# rs_vec (vendored)

`rs_vec.hpp` — AVX2 interleaved Reed-Solomon codec over GF(2^8), taken from the
sibling project `C:\Users\naw19\qt_projects\rs-vec` without changes.

* Field: GF(2^8) with the primitive polynomial 0x11D, generator roots
  α¹ … α^(2t), 32-way interleaved (structure-of-arrays) codewords.
* License: MIT (see `LICENSE`).

The header is included by exactly one translation unit,
`src/redundancy_avx2.cpp`, which is compiled with `-mavx2`.  Nothing else in the
project includes it, so the rest of the build stays on the baseline ISA and the
codec is reachable only after `lza::simd::has_avx2()` says the CPU can run it.

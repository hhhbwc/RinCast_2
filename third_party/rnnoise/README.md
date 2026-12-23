# RNNoise (vendored)

- Upstream: https://github.com/xiph/rnnoise (GitHub mirror of https://gitlab.xiph.org/xiph/rnnoise)
- Commit cloned: `0a8755f8e2d834eff6a54714ecc7d75f9932e845df35f8b59bc52a7cfe6e8b37` (2026-12-19)
- License: BSD-3-Clause (see `COPYING`); keep the copyright notice in source files and `COPYING`
  when redistributing.
- Model: the bundled sparse "little" model from
  `https://media.xiph.org/rnnoise/models/rnnoise_data-<model_version>.tar.gz`
  (tarball sha256 `0a8755f8e2d834eff6a54714ecc7d75f9932e845df35f8b59bc52a7cfe6e8b37`, matching
  upstream `model_version`), extracted as `src/rnnoise_data_little.c/.h` and renamed to
  `src/rnnoise_data.c/.h` exactly as upstream's README instructs. Weights are compiled into the
  binary (~5.7 MB of model arrays; `-DUSE_WEIGHTS_FILE` is not used). The full model
  (`rnnoise_data.c` from the same tarball) is not vendored.
- Sources compiled: `denoise.c rnn.c pitch.c kiss_fft.c celt_lpc.c nnet.c nnet_default.c
  parse_lpcnet_weights.c rnnoise_tables.c rnnoise_data.c` (see `shared/CMakeLists.txt`,
  target `rincast-rnnoise`). The optional x86 RTCD/SSE/AVX kernels are not enabled; ARM builds
  use the NEON/generic paths selected by `src/vec.h`, x86 uses the generic C path.
- Used through `shared/include/rc/rnnoise_denoise.h` (`rc::RnNoiseDenoiser`), 48 kHz mono,
  480-sample (10 ms) frames, int16-scale float inside, normalized float at the wrapper boundary.

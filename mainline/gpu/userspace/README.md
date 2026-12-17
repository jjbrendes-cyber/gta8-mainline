# GPU userspace proof (Mesa panfrost on mainline 7.3.9)

Goal: show that the Mali-G52 renders under mainline, through the render node
(/dev/dri/renderD128). It doesn't use simpledrm/kmsro, so no software fallback.

## Files
- build-gpu-user.sh: run in WSL. Fetches Alpine v3.25 apk-tools-static and installs the aarch64 packages
  into ~/code/ml-gpu-user/root. That tree is 294 MB because it includes the full mesa-demos/X deps and libLLVM.
  The script also builds a sysroot for compiling, then runs make-slim.sh.
  How the packages are checked: apk verifies the signed APKINDEX and every package against the Alpine keys,
  with --no-scripts. The bootstrap apk-tools-static and alpine-keys .apk files are re-fetched through apk
  with those keys and cmp'd, which checks that they are consistent with each other.
- make-slim.sh: builds gpu-proof (aarch64 gcc + Alpine musl sysroot, interpreter /alpine/lib/ld-musl-aarch64.so.1)
  and ~/code/ml-gpu-user/slim (52 MB). The slim tree holds only the NEEDED closure of gpu-proof, eglinfo, kmscube,
  peglgears, es2_info and dri_gbm.so, with libLLVM.so.23.1 (170 MB) replaced by a generated stub
  (328 functions + 7 objects). Mesa's libgallium links LLVM only for llvmpipe and the CPU paths.
  Every stub call prints `llvm-stub: called <name>`. At library load, LLVMIsMultithreaded and LLVMStartMultithreaded
  are always called, and they return 0 harmlessly. Any other stub name in the log means Mesa went to a software path.
  `FULL=1 bash make-slim.sh` keeps the real libLLVM (~220 MB tree).
- gpu-proof.c does the following:
  1. Sets up GBM on renderD128, EGL on the GBM platform, and a surfaceless GLES2 context with an FBO at the fb0 size.
  2. Prints GL_RENDERER and fails if it isn't "Mali".
  3. Pixel test: clears to blue, draws a red triangle, and reads back the center and corner pixels.
  4. Draws 100 frames of a 96-iteration Mandelbrot plus an RGB triangle, with glFinish each frame, and reports fps and Mpix/s.
  5. Copies the last frame into /dev/fb0 via mmap.

  Exit code 0 means PASS. For a host self-test, set GPU_PROOF_SURFACELESS=1.
- run-gpu-proof.sh: what init.sh calls. It doesn't chroot. It runs the binaries through
  /alpine/lib/ld-musl-aarch64.so.1 --library-path and sets LIBGL_DRIVERS_PATH/GBM_BACKENDS_PATH.
  It sleeps 20 s (GPU_PROOF_DELAY) so touchpaint draws first, then runs gpu-proof, then `eglinfo -B -p surfaceless`.
  Every line goes to /dev/kmsg as `gpu-proof: ...` and to /tmp/gpu-proof.log.

## Verified on the PC (qemu-aarch64 from Alpine, ~/code/ml-gpu-user/qemu-x86)
- The slim tree loads with the stub: musl binds every symbol at load, and none was missing.
- The full tree with llvmpipe ran gpu-proof end to end. Pixel test OK (255,0,0 / 0,0,255), shaders compile,
  and it reported FAIL only because the renderer was llvmpipe, as expected. The panfrost path itself can only be tested on the tablet.

## Integration
ml-build.sh, after the `cp ~/code/touchpaint ...` line:
```
cp -a ~/code/ml-gpu-user/slim $R/alpine        # 52 MB; use ~/code/ml-gpu-user/root for the full 294 MB tree
```
(The initramfs is uncompressed, so Image grows by ~52 MB.)

init.sh, after the touchpaint line, with /dev/kmsg, /sys and /proc already mounted:
```
[ -x /alpine/run-gpu-proof.sh ] && { /alpine/run-gpu-proof.sh & log "gpu-proof started"; }
```
Read the result: `dmesg | grep gpu-proof` (expect `GL_RENDERER=Mali-G52 ...` and `RESULT: PASS`).
Check `dmesg | grep llvm-stub` too.

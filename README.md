# MCC - Maynix Compiler Collection

MCC is a C compiler for the Maynix architecture with support for:
- MAYN32 and MAYN64 targets
- Optimizations (-O0, -O1, -O2)
- Hardware acceleration for:
  - Division operations (soft, syscall, portal)
  - Floating-point operations (auto, portal, soft, syscall)
  - DMA engine macros (__MAYN_DMA__)
  - FPU support (__MAYN_FPU__)
  - XALUS support (__MAYN_XALUS__)

## New Features in this Upgrade

### Pragma-based Hardware Module Requirements
Added support for specifying hardware module requirements using pragmas:
```c
#pragma mayn_require("portal_div")
#pragma mayn_require("portal_fpu") 
#pragma mayn_require("dma_engine")
```

### XALUS Integration
Enhanced support for Maynix Accelerator Library (XALUS):
- XALUS function recognition and mapping
- XALUS-specific optimization passes
- Code generation support for XALUS operations

### Enhanced Optimization
- Advanced peephole optimizations
- Better constant folding
- Improved dead code elimination
- Strength reduction for loops

## Command-Line Options

```
  -c                  Compile to relocatable MOBJ v2 (.mo)
  --mexe              Emit _mexe_entry & syscall divide trampolines
  -O0, -O1, -O2       Optimization level (default: -O2)
  -m32, -m64          Target MAYN32 or MAYN64 (default: -m64)
  -mdiv=soft|syscall|portal  Divide lowering mode
  -mdma               Enable DMA engine macros (__MAYN_DMA__)
  -mfpu               Alias for -mfpu=portal (also defines __MAYN_FPU__)
  -mfpu=auto|portal|soft|syscall  Float lowering mode (default: auto)
  -mxalus             Enable XALUS support
  -mrequire=<module>  Require specific hardware module
  --enable-xalus      Explicitly enable XALUS
  -I<dir>             Add include search path
  -D<name>[=val]      Define preprocessor macro
  -Wall, -Wextra      Enable diagnostic warning sets
  -Werror[=<warn>]    Treat warnings (or specific warning) as errors
  -W<warn>, -Wno-<w>  Enable/disable individual warning
  -w                  Inhibit all warnings
  -ferror-limit=<N>   Stop after N errors (default: 20)
```

## Build Instructions

To build MCC:

```bash
make
```

To build for Maynix self-hosting:

```bash
make selfhost
```

To run tests:

```bash
make test
```
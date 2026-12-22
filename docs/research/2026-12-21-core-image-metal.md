# Core Image on our Metal device
<!-- SPDX-License-Identifier: MIT -->

Findings below come from reverse engineering `CoreImage` and `Metal` on macOS 27.2.1 and from board runs on `darwin-pi5` (`DtvMetalDevice` over Mesa V3D).

## The two crashes

### Crash 1: kernel creation (`+[CIColorKernel kernelWithString:]`)

Observed on the board (`m27-hw-90/91`):
`+[CIColorKernel kernelWithString:]` -> `-[CIKernel _initWithString:andCIKernelLibrary:usingCruftCompatibility:isInternal:] + 1952` -> `CIKernelReflection::consolidate(A, B) + 184`, faulting on a byte write to address `0`.

`consolidate(A, B)` initializes its result as a copy of `B`, then copies `A`'s `vector<CI::KernelArgumentType>` (at `+0x20`, one entry per parameter) element by element into the result's vector, which keeps `B`'s size.
Because `B`'s vector was empty (size 0, null backing buffer, inferred), the first element write dereferences address `0`.

The `supportsFamily` `1007` query seen before the fault is unrelated: it comes from Metal's `initWorkarounds` and `CIMetalDeviceSupportsFamilyApple7` (`MetalTextureManager::create_intermediate`), not from this path.

Board test: setting `CI_USE_MTL_DAG_FOR_CIKL_SRC=0` in the environment skips building `B`, and `kernelWithString:` returns a kernel.

### Crash 2: rendering (`[CIContext render:toBitmap:]`)

Observed on the board during `[CIContext render:toBitmap:]` on `DtvMetalDevice` (after bypassing Crash 1 with `CI_USE_MTL_DAG_FOR_CIKL_SRC=0`, inferred):
A write at offset `0x28` inside a block of `CI::ProgramNode::create_program_and_arguments`, where the program object pointer is `NULL`.

On a Metal context, the program is produced by `CI::create_metal_dag` (when `CI_ENABLE_METAL_DAG` is enabled, default `1`).
The legacy route, `CI::MetalContext::createMainProgram`, returns `NULL` by design.
Inside `create_metal_dag`, `MetalDAGHelper::analyze_kernels` requires each kernel to be `"metal stitchable linkable"` or `"metal extern linkable"`.
A CIKL kernel built with `CI_USE_MTL_DAG_FOR_CIKL_SRC=0` has no Metal function, so the DAG is empty and the program is `NULL`.
No knob can give a Metal-function-less kernel a program on a Metal context.

## The cause: stitchable function metadata through a nil `-compiler`

In `CIKernelReflection`, `A` and `B` come from two independent sources:
- `A` comes from the CIKL parser (`fosl_filter_kernelpool_getNumKernelParameters`, `getParamType`, `getParamName`).
- `B` is built only when `CI_USE_MTL_DAG_FOR_CIKL_SRC` is non-zero (default `1`) and a Metal device exists.

To build `B`, `createMetalLibraryFromFoslPool` translates CIKL into Metal source with a `[[stitchable]]` function, and `+[CIKernelLibrary libraryWithSource:error:]` compiles it via `-[MTLDevice newLibraryWithSource:options:error:]`.
Then `reflect(CIKernelLibrary*, name)` reads `[fn returnType].dataType`, `[fn functionType]` (`5`), `[fn arguments]`, and per argument: `type`, `name`, `dataTypeDescription.dataType`, plus struct `typeName` and `members`.

Metal populates `arguments` and `returnType` of a type-5 (stitchable) function only in `-[_MTLFunctionInternal initializeStitchableFunctionMetadata]`.
That method sends `[[device compiler] reflectionWithFunction:options:0x20000000 sync:YES completionHandler:]`.
Because base `-[_MTLDevice compiler]` returns `nil` and `DtvMetalDevice` does not override `-compiler`, the message is a no-op (inferred: the completion handler never executes), leaving both `arguments` and `returnType` as `nil`.
Core Image interprets `nil` `arguments` as zero arguments, leaving `B`'s argument vector empty while `A` holds the CIKL parameter count, which triggers the null write in `consolidate(A, B)`.

Reflection codes checked by `reflect(CIKernelLibrary*, name)`:

| Reflection field | Recognized values |
| --- | --- |
| Argument `type` (counted) | `0x1c` or `0x12` (non-public codes, by-value), `2` (texture) |
| Argument `dataTypeDescription.dataType` (counted) | `1` (struct; also reads `typeName` and `members`) |
| Return `dataType` | `6` (`float4`), `0x13` (`half4`), `4` (`float2`) |

## Knobs and how they are read

Core Image's `get_int(name)` reads `getenv(name)` first and falls back to the `NSUserDefaults` suite `"com.apple.coreimage"`.
Each knob is read once per process.

| Knob | Default | Effect observed in `CoreImage` (macOS 27.2.1) |
| --- | --- | --- |
| `CI_USE_MTL_DAG_FOR_CIKL_SRC` | `1` | Translates CIKL to `[[stitchable]]` Metal source and builds reflection `B`. Setting `0` avoids Crash 1 on the board, but omits the Metal function and causes Crash 2 at render time. |
| `CI_ENABLE_METAL_DAG` | `1` | Enables `CI::create_metal_dag`; disabling falls back to `CI::MetalContext::createMainProgram`, which returns `NULL` by design (inferred: also hits Crash 2). |
| `CI_ENABLE_FUNCTION_STITCHING` | non-zero (inferred) | When `0`, selects mode 1 (extern linking) instead of function stitching. |

Separately, the driver-side toggle `dtvmetal_ci=` gates the stitchable reflection fix in `DtvMetalDevice`.

## The render path that follows: function stitching

Once stitchable reflection is answered, `[CIContext render:toBitmap:]` enters the default function-stitching mode:
1. Core Image builds a `StitchableFunctionDAGDescriptor`.
2. It calls `-[MTLDevice newLibraryWithDescriptor:error:]` -> `-[_MTLDevice newLibraryWithStitchedDescriptor:error:]` -> `MTLLibraryBuilder::newLibraryWithDAG`.
3. `newLibraryWithDAG` sends an `MTLCompilerStitchingRequest` over the compiler connection (the route `newLibraryWithSource` uses, not `-[_MTLDevice compiler]`).
4. Core Image fetches the stitched kernel with `newFunctionWithName:` and compiles it via `newComputePipelineStateWithDescriptor:options:reflection:error:`.

Alternative DAG modes observed in `CoreImage`:
- **Mode 1 (extern linking)**: selected when `CI_ENABLE_FUNCTION_STITCHING=0`.
- **Mode 3 (uber shader)**: requires `supportsFamily` `1006`, to which `DtvMetalDevice` answers no.

## Fix under way and what remains unknown

**Fix under way**: on `DtvMetalDevice` (behind `dtvmetal_ci=`), answer `-[_MTLFunctionInternal arguments]` and `returnType` for type-5 stitchable functions directly from their AIR.
This supplies the metadata `reflect(CIKernelLibrary*, name)` expects so `B` matches `A` and `consolidate(A, B)` succeeds without implementing `-[_MTLDevice compiler]` (inferred).

**What remains unknown**:
- Whether `MTLLibraryBuilder::newLibraryWithDAG` and `MTLCompilerStitchingRequest` over the compiler connection work on `DtvMetalDevice` on the board is not known yet.
- Whether the stitched function returned by `newFunctionWithName:` compiles cleanly through `newComputePipelineStateWithDescriptor:options:reflection:error:` and renders expected output on Mesa V3D (inferred).
- Whether mode 1 (`CI_ENABLE_FUNCTION_STITCHING=0`, extern linking) works as a fallback on our device if function stitching hits another driver limitation (inferred).
- Whether other Core Image kernels rely on non-public argument types or struct layouts beyond those seen so far (`0x1c`, `0x12`, `2`, struct `dataType` `1`) (inferred).

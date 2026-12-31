# Static quantized models

`tiku_kits_ml_chain_s8` executes an ordered array of quantized int8 dense
layers. Enable it with `TIKU_KIT_ML_INFERENCE_ENABLE=1`; this includes the
dense operator and shared compute. Provider and CMSIS-NN selection use the
[dense operator flags](../operators/README.md).

The model contains a pointer to immutable dense descriptors and their
count. Each layer's input count and zero point match the preceding output.
Its activation bounds can express a clamped hidden tensor, including ReLU
by setting the lower bound to that tensor's zero point. The caller supplies
consistent quantization scales through each layer's multiplier and shift.
The runtime checks dimensions and zero points; it has no floating-point
scale metadata to validate.

`tiku_kits_ml_chain_workspace_size` returns three times the largest layer
output count, in bytes, or zero for invalid shape metadata. This space
holds two alternating intermediate tensors and dense output staging.
The workspace requires byte alignment. There is no heap allocation or
fixed maximum layer count. The query validates shape metadata and its
address spans; it does not evaluate weights, biases or scaling arrays.

The input count must equal the first layer's input count. Output capacity
must cover the last layer's outputs. The required workspace span and the
logical output span are disjoint from each other and from the input,
model descriptors and every layer's weights, bias and scaling arrays.
The runtime checks these spans before executing the first layer, so an
intermediate tensor cannot overwrite a later layer's parameters.

The dense operator validates and evaluates each layer. Only after the last
layer succeeds does the runtime copy its result to the caller's output.
An error leaves that output unchanged, including failures after earlier
layers have run. Workspace can change on failure. Calls use independent
workspace/output buffers and immutable shared models; compute tracing
must be disabled or serialized for concurrent calls.

The dense-chain entry point accepts static C dense descriptors. Compiled
NPU models retain the TikuOS `interfaces/npu` execution path and require
their device-specific artifact and backend.

## Tests

```bash
make -C TikuBench/tests/host/nonkernel chain compute-contract
```

The `ml-chain` TikuBench category executes a 16→3→1 model with clamped
hidden activations, output `17` and nine bytes of workspace. It checks
insufficient workspace, a later accumulator overflow and protection of
future layer parameters. Host tests also exercise one- and three-layer
models and incompatible tensor connections. The
`model-future-weights-unprotected` defect removes the preflight weight
check so that workspace writes occur before a later layer rejects them.


## Mixed models and model files

`tiku_kits_ml_model_s8` accepts a sequential list of dense, Conv2D, depthwise
convolution, max/average pooling and reshape descriptors. Image tensors use NHWC layout, batch one.
Each layer checks its input shape and zero point against the previous
output. Dense flattens its input; reshape preserves element count and
quantization. The workspace query reserves two largest-output buffers
plus the largest operator scratch requirement; pooling and reshape have
none. The executor protects all layers' parameter spans before writing
intermediates and publishes output after the last layer succeeds. The
dense-chain API remains available.

### A prepared model

A model that runs more than a few times is prepared once, when it loads:

```c
static int64_t memory[READY_BYTES / 8];     /* tiku_kits_ml_model_ready_size() */
static tiku_kits_ml_model_ready_t ready;
if (tiku_kits_ml_model_prepare(&ready, &model, memory, sizeof(memory)) == 0) {
    status = tiku_kits_ml_model_run(&ready, input, input_bytes, output,
                                    output_bytes, workspace, workspace_bytes);
}
```

`tiku_kits_ml_model_prepare()` checks the model's shapes, weights and scales
and keeps what each dense, convolution and depthwise layer needs, about 130
bytes a layer and four for each output channel. `tiku_kits_ml_model_run()` takes the same
workspace as `tiku_kits_ml_model_s8()` and gives the same outputs and errors.
The model and the memory must not change in between.

A layer that some input could overflow keeps its checks and runs as in an
unprepared model. So do dense layers in a build with a vendor library, whose
rows stay on it.

On the TikuComputer-Apollo's Apollo510 at 96 MHz a network with a 28 by 28
input, two 3 by 3 convolutions of 8 and 16 filters, two poolings and a dense
layer of 10 outputs takes 3.37 ms and 66 µJ prepared, 3.55 ms and 69 µJ
unprepared, and 41 ms and 692 µJ in C. A keyword network of 2.7 million
products (49 by 10 input, a 10 by 4 convolution, four pairs of a depthwise and
a 1 by 1 convolution with 64 channels, an average and 12 outputs) takes
20.1 ms and 446 µJ prepared, 22.1 ms and 477 µJ unprepared, and 337 ms and
5.67 mJ in C, with 24 KB of workspace and 3.8 KB of prepared layers.

A depthwise layer that some input could overflow is refused at each run with
the range status, prepared or not.

The offline [model converter](../tools/README.md) imports quantized
TensorFlow Lite models and versioned JSON into these static C descriptors.
It rejects unsupported operators, branching graphs, dynamic shapes,
asymmetric weights and incompatible quantization. Parsing and model
conversion run on the computer; device execution requires no heap or
FlatBuffer parser. Neither runtime executes ONNX, attention, softmax,
recurrent graphs or graphs with branches.

`ml-cnn` runs an imported Conv2D → average pool → reshape → dense model
whose output is `13`, a generated per-channel model, both prepared as well,
padding and negative tie fixtures, scratch rejection and future-parameter
protection. Host tests compile and execute 240 generated models, half of them
with a depthwise layer, prepared and not, against exact rational expectations
and check malformed imports. Their mutations must fail the
padding, pooling and future-parameter regression inputs.

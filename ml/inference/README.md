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

`tiku_kits_ml_model_s8` accepts a list of dense, Conv2D, depthwise
convolution, max/average pooling, reshape and add descriptors. Image tensors
use NHWC layout, batch one. Dense flattens its input; reshape preserves
element count and quantization. The executor protects all layers' parameter
spans before writing intermediates and publishes output after the last layer
succeeds. The dense-chain API remains available.

A layer takes the output of the layer before it, unless its `input` names
another tensor: `TIKU_KITS_ML_OUTPUT(n)`, the output of an earlier layer `n`,
or `TIKU_KITS_ML_INPUT`, the model's input. An add names its second tensor in
`other` the same way. The model's output is that of its last layer, and every
other output is read by some later layer. The shape and the zero point of
each tensor are checked where it is read.

An output stays in the workspace until the last layer that reads it. A new one
takes the free place that fits it best, a sum takes the place of an operand it
reads last, and a reshape takes none. The workspace is the places at their
largest and the largest scratch of an operator. A model that would hold more
than eight tensors at a time is refused.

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
and keeps what each layer needs, about 140 bytes a layer and four for each
output channel. `tiku_kits_ml_model_run()` gives the outputs and the errors of
`tiku_kits_ml_model_s8()`, in a workspace of `ready.bytes`. That is at most
`tiku_kits_ml_model_workspace_size()` and often less, since a prepared
convolution does not stage its output. The model and the memory must not
change in between.

A layer that some input could overflow keeps its checks and runs as in an
unprepared model. So do dense layers in a build with a vendor library, whose
rows stay on it.

Three networks with made-up weights on the TikuComputer-Apollo's Apollo510 at
96 MHz, prepared, energy above idle at the board's 5 V input. The last two have
their weights in the MRAM and the shapes of the keyword and the image network
of the MLPerf Tiny benchmark:

| Network | Products | Helium | C | Workspace |
|---|---|---|---|---|
| 28 by 28 input, two convolutions, two poolings, dense | 0.29 million | 3.37 ms, 66 µJ | 41 ms, 692 µJ | 8.8 KB |
| 49 by 10 input, convolution, four pairs of depthwise and 1 by 1 | 2.7 million | 18.6 ms, 416 µJ | 337 ms, 5.75 mJ | 16.6 KB |
| 32 by 32 by 3 input, seven 3 by 3 convolutions, three shortcuts | 12.5 million | 41.3 ms, 1.07 mJ | 1.12 s, 19.8 mJ | 53.8 KB |

A depthwise layer that some input could overflow is refused at each run with
the range status, prepared or not.

The offline [model converter](../tools/README.md) imports quantized
TensorFlow Lite models and versioned JSON into these static C descriptors.
It rejects unsupported operators, dynamic shapes, asymmetric weights and
incompatible quantization. Parsing and model
conversion run on the computer; device execution requires no heap or
FlatBuffer parser. Neither runtime executes ONNX, attention, softmax or
recurrent graphs.

`ml-cnn` runs an imported Conv2D → average pool → reshape → dense model
whose output is `13`, a generated per-channel model, both prepared as well,
padding and negative tie fixtures, scratch rejection and future-parameter
protection. It also runs a convolution with a shortcut round it. Host tests
compile and execute 240 generated chains, half of them with a depthwise layer,
and more than 300 random graphs of layers that read any earlier tensor,
prepared and not, against exact rational expectations. They check that a run
stays inside its workspace, and malformed imports. Their mutations must fail the
padding, pooling and future-parameter regression inputs.

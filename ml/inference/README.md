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
convolution, max/average pooling, reshape, add and softmax descriptors. Image tensors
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
takes the free place that fits it best, a sum or a softmax takes the place of an
operand it reads last, and a reshape takes none. The workspace is the places at their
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

The four int8 reference models of the MLPerf Tiny benchmark on the
TikuComputer-Apollo's Apollo510, prepared, with their weights in the MRAM.
Energy is above idle at the board's 5 V input. C is the reference code of the
operators, at `-Os` as TikuOS is built and at `-O2`:

| Model | Weights | Helium, 96 MHz | C `-Os`, 96 MHz | C `-O2`, 96 MHz | Helium, 250 MHz | Workspace | Prepared layers |
|---|---|---|---|---|---|---|---|
| keywords, `kws_ref_model` | 22.0 KB | 19.2 ms, 418 µJ | 337 ms, 5.70 mJ | 233 ms, 4.34 mJ | 7.39 ms, 572 µJ | 16.6 KB | 4.2 KB |
| images, `pretrainedResnet_quant` | 77.4 KB | 44.0 ms, 1.11 mJ | 1.12 s, 19.9 mJ | 709 ms, 14.2 mJ | 17.0 ms, 1.54 mJ | 53.8 KB | 3.6 KB |
| person or none, `vww_96_int8` | 208 KB | 60.3 ms, 1.27 mJ | 989 ms, 17.0 mJ | 685 ms, 12.5 mJ | 23.6 ms, 1.69 mJ | 57.6 KB | 15.3 KB |
| machine sounds, `ad01_int8` | 264 KB | 2.25 ms, 74 µJ | 22.2 ms, 420 µJ | 13.7 ms, 303 µJ | 1.40 ms, 108 µJ | 0.8 KB | 8.1 KB |

The keyword model is right on 901 of the benchmark's 1,000 test inputs and the
image model on 8,707 of the 10,000 test images of CIFAR-10, on a computer. The
board gave the same outputs for the first 200 and the first 50 of them.

A depthwise layer that some input could overflow is refused at each run with
the range status, prepared or not.

### A model from a file

`model_import.py` also writes a model as a `.tkm` file. A program opens it where
it lies, in `/data` or in any memory it can read, and the weights are read in
place:

```c
tiku_kits_ml_model_t model;
const void *file;
size_t bytes;
if (tiku_tfs_map(tiku_vfs_tree_data_store(), "kws.tkm", &file, &bytes) == TFS_OK &&
    tiku_kits_ml_file_open(&model, file, bytes, layers, sizeof(layers)) == 0) {
    /* prepare and run it as any other model */
}
```

`layers` is `tiku_kits_ml_file_layers_size(file, bytes)` bytes of RAM, 108 a
layer on the Apollo510. The file and that memory stay as they are while the
model is in use. `tiku_kits_ml_file_open()` checks the file's length, its CRC-32
and that every weight and scale lies inside it, and refuses a model that
`tiku_kits_ml_model_s8()` would refuse.

A shell built with `TIKU_KIT_ML_INFERENCE_ENABLE=1` has the `model` command:

```
tikuOS:/> model info /data/kws.tkm
layers: 13
input: 49 x 10 x 1, 490 bytes
output: 1 x 1 x 12, 12 bytes
memory: 5576 bytes prepared, 24128 to run at most
tikuOS:/> model run /data/kws.tkm /data/clip.bin
output: -128 -128 -128 -128 -128 -128 -128 127 -128 -128 -128 -128
largest: 127 at 7
prepared: 2.838 ms
run: 18.920 ms
```

The input is a file of int8 values in the order the model takes them. A count
after it runs the model that many times and prints the time of one. `recv` puts
a file into `/data`. Run from their files, the four models above take 18.8, 42.6,
61.0 and 2.25 ms at 96 MHz.

The offline [model converter](../tools/README.md) imports quantized
TensorFlow Lite models and versioned JSON into these static C descriptors.
It rejects unsupported operators, dynamic shapes, asymmetric weights and
incompatible quantization. Parsing and model
conversion run on the computer; device execution requires no heap or
FlatBuffer parser. The chain runs dense layers only, and neither runtime runs
ONNX files, attention or recurrent layers.

`ml-cnn` runs an imported Conv2D → average pool → reshape → dense model
whose output is `13`, a generated per-channel model, both prepared as well,
padding and negative tie fixtures, scratch rejection and future-parameter
protection. It also runs a convolution with a shortcut round it. Host tests
compile and execute 240 generated chains, half of them with a depthwise layer,
and more than 300 random graphs of layers that read any earlier tensor,
prepared and not, against exact rational expectations. They check that a run
stays inside its workspace, and malformed imports. Their mutations must fail the
padding, pooling and future-parameter regression inputs.

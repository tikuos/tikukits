# Offline int8 model conversion

`model_import.py` converts JSON or TensorFlow Lite into a C header for
`tiku_kits_ml_model_s8`, or into a `.tkm` file that a board opens from its
storage. It uses Python's standard library for JSON. Install
`requirements.txt` in a computer-side Python environment to read TensorFlow
Lite FlatBuffers. The pinned schema is `tflite==2.18.0`.

From the TikuOS checkout:

```bash
python3 -m pip install -r tikukits/ml/tools/requirements.txt
python3 tikukits/ml/tools/model_import.py network.tflite network.h --symbol network
python3 tikukits/ml/tools/model_import.py network.tflite network.json --emit-json
python3 tikukits/ml/tools/model_import.py network.json network.h --symbol network
python3 tikukits/ml/tools/model_import.py network.tflite network.tkm
```

Include the header and query `tiku_kits_ml_model_workspace_size(&network)`.
Provide that many bytes, exact input bytes and enough output capacity to
`tiku_kits_ml_model_s8`. Generated weights and metadata are immutable;
the application decides their placement and supplies writable buffers.
The device does not parse JSON or FlatBuffers. A `.tkm` file is read with
`tiku_kits_ml_file_open()`, or by the shell's `model` command
([inference](../inference/README.md)).
`tiku_kits_ml_model_prepare()` readies a model that runs many times
([inference](../inference/README.md)).

## Model files

A `.tkm` file is 32-bit little-endian words and then the weights, biases,
multipliers and shifts, each at a multiple of 4 bytes. Places are in bytes from
the start of the file.

| Words | Head |
| --- | --- |
| 0 | `TKM1` |
| 1 | the length of the file in bytes |
| 2 | CRC-32 of the bytes from word 3 on |
| 3 | the number of layers |
| 4 to 7 | the input's height, width, channels and zero point |

Each layer follows with 28 words. Words that its kind does not use are zero, and
the reader refuses a file where one is not.

| Words | Layer |
| --- | --- |
| 0 | kind: 0 dense, 1 Conv2D, 2 pooling, 3 reshape, 4 depthwise, 5 add, 6 softmax |
| 1 | its input: 0 the layer before, n + 1 layer n, 4294967295 the model's input |
| 2 to 4 | the shape of its input, or a reshape's output; none for dense |
| 5 to 14 | kernel, stride, dilation (height, width) and padding (top, bottom, left, right), for a Conv2D, depthwise or pooling layer |
| 15 on, weighted | inputs of a row, outputs, number of scales, places of weights, bias (0 without one), multipliers and shifts, input and output zero points, clamp |
| 15 on, pooling | 0 maximum or 1 average, zero point, clamp |
| 15 on, add | the other input as in word 1, then zero point, multiplier and shift of each input, left shift, multiplier, shift and zero point of the sum, clamp |
| 15 on, softmax | multiplier, left shift |

## TensorFlow Lite subset

The input is schema version 3 (`TFL3`), with one subgraph, one input and one
output, that of the last operator. An operator reads any earlier tensor. Tensors
have static dimensions, batch one, int8 activations, symmetric int8 weights and
optional int32 bias. A shape signature may leave the batch open. Activations
use per-tensor scales and zero points; weights use per-tensor or output-channel
scales. Bias scales must equal input scale
times weight scale. Sparse, variable, external-buffer and dynamic-shape
models are rejected.

| Operator | Accepted versions | Options |
| --- | --- | --- |
| Conv2D | 1, 3 | NHWC/OHWI, stride, dilation, SAME or VALID |
| DepthwiseConv2D | 1, 3 | NHWC/1HWO, any depth multiplier, stride, dilation, SAME or VALID |
| FullyConnected | 1, 4, 9, 12 | Default weights format, flattened batch one |
| MaxPool2D, AveragePool2D | 1, 2 | SAME or VALID, unchanged quantization |
| Reshape | 1 | Constant shape or options, unchanged element count |
| Add | 1, 2 | Two earlier tensors of one shape |
| Softmax | 1, 2 | Over the last dimension, of at most 4,095 values; positive beta |

Fused NONE, RELU, RELU6 and RELU_N1_TO1 activations become quantized clamp
bounds. The converter calculates Q31 multipliers and exponents from scale
ratios; exponents below -31 flush to zero, and those above 30 are rejected.
Execution uses the operator contract's double rounding. The outputs of the
files the tests build and of 300 random add layers, 163,600 values, equal those
of the reference kernels of `ai-edge-litert` 1.0.1; its optimized kernels
differed in 4 of them. Results are not promised to match a build configured
for single rounding.

The four int8 reference models of the MLPerf Tiny benchmark convert as they
are published (`kws_ref_model`, `pretrainedResnet_quant`, `vww_96_int8` and
`ad01_int8`), and their outputs equal those of the same reference kernels.
[Inference](../inference/README.md) has their times and energy.

Unsupported operators and graph structures fail conversion with an error;
they are not omitted. This is a model subset, not a general TensorFlow Lite
interpreter or an ONNX importer.

## JSON version 1

The root has `version: 1`, `input_shape: [height,width,channels]`, an int8
`input_zero_point`, and a nonempty `layers` array. Unknown fields are
rejected. Shapes and quantization connections are derived in layer order.

| Layer `op` | Required fields | Optional fields |
| --- | --- | --- |
| `dense` | `outputs`, `weights`, `multiplier`, `shift`, `output_zero_point` | `bias`, `activation` |
| `conv2d` | `kernel`, `channels`, `weights`, `multiplier`, `shift`, `output_zero_point` | `bias`, `stride`, `dilation`, `padding`, `activation` |
| `depthwise_conv2d` | as `conv2d`; `channels` is a multiple of the input's | as `conv2d` |
| `max_pool2d`, `average_pool2d` | `kernel` | `stride`, `dilation`, `padding`, `activation` |
| `reshape` | `shape` | none |
| `add` | `other`, `multiplier`, `shift`, `output_zero_point` | `left_shift`, `activation` |
| `softmax` | `multiplier`, `left_shift` | none |

Every layer may have an `input`, the number of the earlier layer it reads, -1
for the model's input; without one it reads the layer before it. The `other`
of an add is the number of its second tensor's layer. Its `multiplier` and
`shift` hold three values, for the two inputs and for their sum, with shifts
of 0 or less; `left_shift` is 20 by default. A softmax runs over the channels
of each place; `multiplier * 2^(left_shift - 31)` is the scale of its input
times 2^26, and its output has a scale of 1/256 and a zero point of -128.

Weights are flat output-major arrays (OHWI for convolution), containing
-127 through 127; those of a depthwise layer have the output last (HWO). Bias is null/absent or one int32 per output channel.
`multiplier` contains nonnegative Q31 integers; `shift` contains exponents
in -31 through 30. Both arrays have one entry or one per output channel.
`kernel`, `stride` and `dilation` are `[height,width]`; default stride and
dilation are `[1,1]`. Padding is `[top,bottom,left,right]`, default zero.
Activation defaults to `[-128,127]`. Pooling preserves its input zero
point and scale. The JSON format has integer scaling metadata; the author
is responsible for consistent real-valued scales between layers.

The checked-in `TikuBench/tests/kits/ml/cnn_fixture.json` is a complete
example. `test_model_import.py` checks deterministic generated headers,
a real FlatBuffer fixture, rejected branches and malformed models, and
executes generated C against independent scalar arithmetic.

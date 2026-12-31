# Quantized operators

The int8 dense layer, convolution and pooling are part of tikuOS:
[`kernel/compute/nn/`](../../../kernel/compute/nn/AGENTS.md) holds the code,
the numerical contract and the errors. This directory keeps the kit's names
for them, which the [static model runtime](../inference/README.md) and
existing programs use. `TIKU_KIT_ML_DENSE_ENABLE=1` includes them, with the
kernel's compute service.

| Kit | Kernel |
|---|---|
| `tiku_kits_ml_dense_s8()` | `tiku_nn_dense_s8()` |
| `tiku_kits_ml_conv2d_s8()` | `tiku_nn_conv2d_s8()` |
| `tiku_kits_ml_pool2d_s8()` | `tiku_nn_pool2d_s8()` |
| `tiku_kits_ml_dense_t`, `tiku_kits_ml_conv2d_t`, `tiku_kits_ml_pool2d_t` | `tiku_nn_dense_t`, `tiku_nn_conv2d_t`, `tiku_nn_pool2d_t` |
| `TIKU_KITS_ML_DENSE_ERR_*` | `TIKU_NN_ERR_*` |

A build that selects the [CMSIS-NN](../backends/cmsis_nn/README.md) or the
[ESP-NN](../backends/esp_nn/README.md) adapter computes the rows of
`tiku_kits_ml_dense_s8()` with that library where it takes them, and the
others with the kernel's layer. Outputs and errors are the same. Convolution
runs on the kernel's operators in every build.

## Example and tests

With the examples checkout present, `TIKU_EXAMPLE_KITS_ML_DENSE=1` selects
`examples/kits/ml/example_ml_dense.c` and enables dense inference. Its
two signed sums produce `34 -34`, using two bytes of caller scratch.
Apply this flag to the board's normal firmware build command with
`HAS_EXAMPLES=1 HAS_TIKUKITS=1`.

```bash
make -C TikuBench/tests/host/nonkernel chain cnn
```

`ml-dense` runs the kit's dense layer and, in an adapter's build, the
vendor's rows on a board. On the FireBeetle 2 ESP32-P4 at 360 MHz, a 256-call
batch of an 8×256 layer with SRAM operands averaged 89.3 µs a call with PIE
and 166.2 µs in C, measured before the rows moved into the compute service.

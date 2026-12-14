"""Generate the optional Core ML fixture for bench_frameworks (coremltools 9)."""

import sys
import numpy as np
from coremltools.models import datatypes
from coremltools.models.neural_network import NeuralNetworkBuilder
from coremltools.models.utils import save_spec, convert_double_to_float_multiarray_type


def generate(path):
    shape = datatypes.Array(3, 128, 128)
    net = NeuralNetworkBuilder([("pixels", shape)], [("result", shape)],
                               disable_rank5_shape_mapping=False)
    source = "pixels"
    rng = np.random.default_rng(55)
    for i, (n, m) in enumerate(((3, 16), (16, 16), (16, 3))):
        target = f"conv{i}" if i < 2 else "result"
        weights = rng.integers(-8, 9, (3, 3, n, m)).astype(np.float32) / 64
        net.add_convolution(target, n, m, 3, 3, 1, 1, "same", 1, weights, None, False,
                            input_name=source, output_name=target)
        if i < 2:
            source = f"relu{i}"
            net.add_activation(source, "RELU", target, source)
    convert_double_to_float_multiarray_type(net.spec)
    save_spec(net.spec, path)


if __name__ == "__main__":
    generate(sys.argv[1])

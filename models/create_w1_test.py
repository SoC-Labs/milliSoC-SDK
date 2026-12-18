
import numpy as np
import tensorflow as tf

INPUT_SIZE = 288
OUTPUT_SIZE = 768

# Deterministic weights and test input
rng = np.random.default_rng(42)

weights = rng.normal(
    0.0, 0.05, (OUTPUT_SIZE, INPUT_SIZE)
).astype(np.float32)

bias = rng.normal(
    0.0, 0.01, (OUTPUT_SIZE,)
).astype(np.float32)

class W1Model(tf.Module):
    @tf.function(input_signature=[
        tf.TensorSpec(
            shape=[1, INPUT_SIZE],
            dtype=tf.float32,
            name="input"
        )
    ])
    def __call__(self, x):
        return tf.matmul(x, weights.T) + bias

model = W1Model()

converter = tf.lite.TFLiteConverter.from_concrete_functions(
    [model.__call__.get_concrete_function()],
    model
)

# Full integer quantisation
def representative_dataset():
    for _ in range(100):
        x = rng.normal(
            0.0, 0.5, (1, INPUT_SIZE)
        ).astype(np.float32)
        yield [x]

converter.optimizations = [tf.lite.Optimize.DEFAULT]
converter.representative_dataset = representative_dataset
converter.target_spec.supported_ops = [
    tf.lite.OpsSet.TFLITE_BUILTINS_INT8
]
converter.inference_input_type = tf.int8
converter.inference_output_type = tf.int8

tflite_model = converter.convert()

with open("w1_test.tflite", "wb") as f:
    f.write(tflite_model)

print("Created w1_test.tflite")
print("Size:", len(tflite_model), "bytes")

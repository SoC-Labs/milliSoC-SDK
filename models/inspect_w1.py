
import tensorflow as tf

interpreter = tf.lite.Interpreter(
    model_path="w1_test.tflite"
)
interpreter.allocate_tensors()

print("Inputs:")
for tensor in interpreter.get_input_details():
    print(tensor["name"], tensor["shape"],
          tensor["dtype"], tensor["quantization"])

print("\nOutputs:")
for tensor in interpreter.get_output_details():
    print(tensor["name"], tensor["shape"],
          tensor["dtype"], tensor["quantization"])

print("\nOperators:")
for op in interpreter._get_ops_details():
    print(op["op_name"])

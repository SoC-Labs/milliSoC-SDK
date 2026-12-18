
import tensorflow as tf

model_path = "micro_speech_int8.tflite"
interpreter = tf.lite.Interpreter(model_path=model_path)
interpreter.allocate_tensors()

print("Inputs:")
for tensor in interpreter.get_input_details():
    print(
        tensor["name"],
        tensor["shape"],
        tensor["dtype"],
        tensor["quantization"]
    )

print("\nOutputs:")
for tensor in interpreter.get_output_details():
    print(
        tensor["name"],
        tensor["shape"],
        tensor["dtype"],
        tensor["quantization"]
    )

print("\nOperators:")
for op in interpreter._get_ops_details():
    print(op["op_name"])

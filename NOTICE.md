# NOTICE — third-party components

This project bundles or links against the following third-party components.
Their licences are reproduced/attributed here as required.

## GPUPixel
- Source: https://github.com/pixpark/gpupixel (built separately, see `scripts/build_app.bat`)
- Licence: MIT
- Used for: GPU beauty pipeline (skin smoothing, whitening, brightness, LUT assets in `res/`)

## ONNX Runtime
- Source: https://github.com/microsoft/onnxruntime (NuGet `Microsoft.ML.OnnxRuntime` 1.20.1)
- Licence: MIT
- Used for: running the face detection / landmark models
- Not committed to this repository; `scripts/fetch_models.ps1` downloads it.

## YuNet face detector (`models/face_detection_yunet_2023mar.onnx`)
- Source: OpenCV Zoo — https://github.com/opencv/opencv_zoo
- Licence: MIT
- Used for: face bounding box detection

## MediaPipe FaceMesh (`models/face_landmark_468.onnx`)
- Source: Google AI Edge MediaPipe — https://github.com/google-ai-edge/mediapipe
- Converted from the official `face_landmark.tflite` with `tf2onnx`
- Licence: Apache License 2.0
- Used for: 468-point face landmarks
- Apache-2.0 requires this attribution; the model file is redistributed unmodified
  apart from the TFLite→ONNX conversion.

## Dear ImGui
- Source: https://github.com/ocornut/imgui
- Licence: MIT
- Used for: the control panel UI (D3D11 backend)

## DirectShow Softcam
- This project ships `softcam.dll` (x86 + x64) built from the local
  `third_party/softcam` tree; see that directory for its own licence.

---

If you redistribute a build of this project you must keep this NOTICE file
together with the binaries.

## Local portrait retouch and skin mask
- Alibaba Tongyi Lab / ModelScope `iic/cv_unet_skin_retouching_torch`, Apache-2.0.
  FP32 U-Net ONNX export from Beauti v0.11.2, adapted here to 160px inference.
- Google MediaPipe canonical face model, Apache-2.0 (triangle indices only).
- See `models/ModelScope-NOTICE.txt` and `models/Apache-2.0.txt` for provenance,
  modifications and licence. Distribute both files alongside the model.

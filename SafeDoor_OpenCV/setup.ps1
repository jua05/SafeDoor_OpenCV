$ErrorActionPreference = 'Stop'
Set-Location -LiteralPath $PSScriptRoot

if (-not (Test-Path -LiteralPath '.venv/Scripts/python.exe')) {
    py -m venv .venv
    if ($LASTEXITCODE -ne 0) { throw 'Failed to create Python environment.' }
}
$python = Join-Path $PSScriptRoot '.venv/Scripts/python.exe'
& $python -m pip install -r requirements.txt
if ($LASTEXITCODE -ne 0) { throw 'Package installation failed.' }

New-Item -ItemType Directory -Path 'models' -Force | Out-Null
$modelPath = Join-Path $PSScriptRoot 'models/face_detection_yunet_2023mar.onnx'
if (-not (Test-Path -LiteralPath $modelPath)) {
    $temporaryPath = "$modelPath.download"
    Invoke-WebRequest -Uri 'https://media.githubusercontent.com/media/opencv/opencv_zoo/main/models/face_detection_yunet/face_detection_yunet_2023mar.onnx' -OutFile $temporaryPath
    if ((Get-Item -LiteralPath $temporaryPath).Length -lt 10000) {
        throw 'Downloaded model is too small. Check the download.'
    }
    Move-Item -LiteralPath $temporaryPath -Destination $modelPath
}
& $python -c "import cv2; detector = cv2.FaceDetectorYN.create('models/face_detection_yunet_2023mar.onnx', '', (320, 320)); print('OpenCV:', cv2.__version__); print('YuNet model loaded successfully.')"
if ($LASTEXITCODE -ne 0) { throw 'Model verification failed.' }
Write-Host 'Setup complete. Run: .\.venv\Scripts\python.exe detect_face.py'

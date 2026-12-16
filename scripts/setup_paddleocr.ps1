param(
    [switch]$CpuOnly,
    [string]$PythonExe = ""
)

$ErrorActionPreference = "Stop"

$RepoRoot = Split-Path -Parent $PSScriptRoot
$VenvDir = Join-Path $RepoRoot ".venv-paddle"
$PaddleRepo = Join-Path $RepoRoot "PaddleOCR-main"

Write-Host "=== DocVault PaddleOCR (PP-OCRv5) Setup ===" -ForegroundColor Cyan

# 1. Locate Python 3.12 / 3.13 / 3.11 (PaddlePaddle officially supports Python 3.9 - 3.13)
if (-not $PythonExe) {
    $candidates = @(
        "C:\ProgramData\Python312\python.exe",
        "C:\Python312\python.exe",
        "C:\Program Files\Python312\python.exe",
        "C:\ProgramData\Python313\python.exe",
        "C:\Python313\python.exe",
        "C:\Program Files\Python313\python.exe"
    )
    foreach ($c in $candidates) {
        if (Test-Path $c) {
            $PythonExe = $c
            break
        }
    }
    if (-not $PythonExe) {
        $py312 = & py -3.12 -c "import sys; print(sys.executable)" 2>$null
        if ($LASTEXITCODE -eq 0 -and $py312) { $PythonExe = $py312.Trim() }
    }
    if (-not $PythonExe) {
        $py313 = & py -3.13 -c "import sys; print(sys.executable)" 2>$null
        if ($LASTEXITCODE -eq 0 -and $py313) { $PythonExe = $py313.Trim() }
    }
}

if (-not $PythonExe -or -not (Test-Path $PythonExe)) {
    Write-Error "Could not find Python 3.12 or 3.13. Install Python 3.12 (64-bit) or pass -PythonExe 'C:\path\to\python.exe'."
    exit 1
}

Write-Host "Using Python: $PythonExe" -ForegroundColor Green

# 2. Create isolated virtual environment
if (-not (Test-Path $VenvDir)) {
    Write-Host "Creating virtual environment at $VenvDir ..."
    & $PythonExe -m venv $VenvDir
    if ($LASTEXITCODE -ne 0) { throw "Failed to create venv." }
}

$VenvPython = Join-Path $VenvDir "Scripts\python.exe"
& $VenvPython -m pip install --upgrade pip

# 3. Detect NVIDIA GPU unless -CpuOnly is passed
$HasNvidia = $false
if (-not $CpuOnly) {
    $nvsmi = Get-Command nvidia-smi -ErrorAction SilentlyContinue
    if ($nvsmi) {
        $gpuName = & nvidia-smi --query-gpu=name --format=csv,noheader 2>$null
        if ($LASTEXITCODE -eq 0 -and $gpuName) {
            $HasNvidia = $true
            Write-Host "Detected NVIDIA GPU: $gpuName" -ForegroundColor Green
        }
    }
}

# 4. Install PaddlePaddle (GPU CUDA 12.6 or CPU)
if ($HasNvidia) {
    Write-Host "Installing PaddlePaddle GPU (CUDA 12.6)..." -ForegroundColor Yellow
    & $VenvPython -m pip install paddlepaddle-gpu==3.2.0 -i https://www.paddlepaddle.org.cn/packages/stable/cu126/
    if ($LASTEXITCODE -ne 0) {
        Write-Warning "CUDA 12.6 wheel install failed; falling back to CPU PaddlePaddle..."
        & $VenvPython -m pip install paddlepaddle
        if ($LASTEXITCODE -ne 0) { throw "Failed to install paddlepaddle." }
    }
} else {
    Write-Host "Installing PaddlePaddle (CPU)..." -ForegroundColor Yellow
    & $VenvPython -m pip install paddlepaddle
    if ($LASTEXITCODE -ne 0) { throw "Failed to install paddlepaddle." }
}

# 5. Install PaddleOCR dependencies from local PaddleOCR-main
if (Test-Path $PaddleRepo) {
    Write-Host "Installing local PaddleOCR-main in editable mode..." -ForegroundColor Yellow
    $env:SETUPTOOLS_SCM_PRETEND_VERSION_FOR_PADDLEOCR = "3.5.0"
    & $VenvPython -m pip install -e $PaddleRepo
    if ($LASTEXITCODE -ne 0) { throw "Failed to install local PaddleOCR-main." }
} else {
    Write-Host "Installing paddleocr from PyPI..." -ForegroundColor Yellow
    & $VenvPython -m pip install paddleocr
    if ($LASTEXITCODE -ne 0) { throw "Failed to install paddleocr." }
}

# 6. Verify import
Write-Host "Verifying PaddleOCR installation..." -ForegroundColor Cyan
& $VenvPython -c "import paddle; from paddleocr import PaddleOCR; print('OK! Paddle:', paddle.__version__, 'CUDA:', paddle.device.is_compiled_with_cuda())"
if ($LASTEXITCODE -ne 0) { throw "PaddleOCR verification failed." }

Write-Host ""
Write-Host "Setup complete!" -ForegroundColor Green
Write-Host "In DocVault -> Settings...:" -ForegroundColor Cyan
Write-Host "  1. Set OCR Engine = PaddleOCR (PP-OCRv5)"
Write-Host "  2. Python Exe = $VenvPython"
Write-Host "  3. PaddleOCR Dir = $PaddleRepo"
Write-Host "  4. Language = el  (handles Greek + English + numbers + EUR)"

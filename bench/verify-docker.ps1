$ErrorActionPreference = 'Stop'
$project = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$results = Join-Path $project ('bench/results/docker-' + (Get-Date -Format 'yyyyMMdd-HHmmss-fff'))
$null = New-Item -ItemType Directory -Path $results
$verify = @'
set -euxo pipefail
apt-get update -qq
DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --no-install-recommends cmake python3
cmake -S /project -B /tmp/build -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON
cmake --build /tmp/build --parallel 4
ctest --test-dir /tmp/build --output-on-failure
mkdir -p /tmp/measurements
# Measure the container filesystem, then export the finished evidence to Windows.
trap 'if test -d /tmp/measurements/run; then cp -a /tmp/measurements/run/. /results/; fi' EXIT
python3 /project/bench/run.py --exe /tmp/build/bench/lsm_bench --output /tmp/measurements/run --keys 2048 --operations 16384 --memtable-bytes 65536
exit 0
# End of input
'@
Write-Host "Results: $results"
$ErrorActionPreference = 'Continue'
$verify.Replace("`r", '') | docker run --rm -i --mount "type=bind,source=$project,target=/project,readonly" --mount "type=bind,source=$results,target=/results" gcc:14-bookworm bash -s 2>&1 | Tee-Object -FilePath (Join-Path $results 'verification.log')
exit $LASTEXITCODE

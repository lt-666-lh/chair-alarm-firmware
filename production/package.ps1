$ErrorActionPreference='Stop'
Set-Location $PSScriptRoot
$env:PYTHONPATH=(Resolve-Path ..\build\prod_lib).Path
python test_station.py
if ($LASTEXITCODE) { throw 'Tests failed' }
New-Item -ItemType Directory -Force ..\production_dist | Out-Null
@"
from pathlib import Path
from zipfile import ZipFile, ZIP_DEFLATED
import station
version = Path('../version.txt').read_text().strip()
with ZipFile('../production_dist/ChairStation-' + version + '.zip', 'w', ZIP_DEFLATED) as z:
    for name in ['panel.py','station.py','README.md','start.pyw']:
        z.write(name, 'ChairStation/production/' + name)
    for _, name in station.PARTS:
        z.write(station.BUILD / name, 'ChairStation/build/' + name)
    for file in (station.BUILD/'prod_lib').rglob('*'):
        if file.is_file() and '__pycache__' not in file.parts and 'bin' not in file.relative_to(station.BUILD).parts:
            z.write(file, 'ChairStation/build/' + file.relative_to(station.BUILD).as_posix())
"@ | python -
if ($LASTEXITCODE) { throw 'Packaging failed' }

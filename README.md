# TWD FMOD Logger

Self-contained Windows x64 DLL injection project for logging FMOD Studio calls in *The Walking Dead: The Telltale Definitive Series*.

## What it does

The DLL patches IAT entries for FMOD Studio imports in loaded modules and logs calls such as:

- `System::loadBankFile`
- `System::getEvent`
- `System::getBus`
- `EventDescription::createInstance`
- `EventInstance::start`
- `EventInstance::setVolume`
- `EventInstance::setParameterByName`
- `EventInstance::getParameter`
- `EventInstance::getDescription`
- `Bus::setVolume`
- `Bus::setMute`

The log is written to `%TEMP%\fmod_logger.txt`.

## Build

Open the folder in Visual Studio 2022 or use:

```bat
cmake --preset vs2022-x64
cmake --build --preset vs2022-x64-release
```

## Run

```bat
injector.exe WDC.exe "C:\full\path\to\fmod_logger.dll"
```

Replace `WDC.exe` with the exact process name if needed.

## Notes

- No MinHook dependency.
- Uses IAT patching only.
- Built as a starting point for the Season 2 music investigation.


## GitHub Actions

Two workflows are included:

- `build-windows`: builds the DLL and injector on push/PR and uploads them as artifacts.
- `release-windows`: builds on tag pushes like `v1.0.0` and attaches a zip to the GitHub Release.

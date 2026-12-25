# CoreCLR Interpreter

See official dotnet/runtime [README.md](https://github.com/dotnet/runtime/blob/main/README.md).

## Build

Pass the following flags to the `build.cmd` or `build.sh` file depending on the target platform:

> `-s clr+libs+clr.hosts -lc Release -rc Debug`

Construct the `CORE_ROOT` environment, including the `corerun` testing binary:

Windows:

> `src\tests\build.cmd x64 Debug CoreCLR GenerateLayoutOnly /p:LibrariesConfiguration=Release`

Linux/macOS:

> `./src/tests/build.sh arm64 Debug CoreCLR GenerateLayoutOnly -p:LibrariesConfiguration=Release`

## Running

The `corerun` binary accepts a `dotenv` file format. The following environment variable can be pasted into a file and passed to the `corerun` binary using the `-e` flag. It runs everything in the interpreter, without falling back to ReadyToRun code or the JIT.

```
DOTNET_InterpMode=3
```

See `src/coreclr/interpreter/interpconfigvalues.h` for the other modes, and for the settings that select, list and dump interpreted methods.

## Running IL scenarios

After building CoreCLR, the following can be executed:

> `.\artifacts\bin\coreclr\windows.x64.Debug\ilasm.exe /EXE /OUTPUT=.\artifacts\tmp\App.dll App.il`
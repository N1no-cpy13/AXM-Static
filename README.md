# AXM Static

A statically typed, compiled variant of the AXM scripting language from Axiom-2D. The compiler is written in C++ and produces native executables through LLVM.

> **Status:** experimental (v1). The language may change.

> [!WARNING]
> **Linux only for now.** AXM Static has only been tested on Linux.
> Native Windows is not supported yet, and macOS is untested.
> Windows users can try WSL, which is also untested.

The dynamically typed, Python-based AXM is a separate project: [Axiom-2D](https://github.com/N1no-cpy13/Axiom-2D).

## Requirements

- A C++17 compiler and a C compiler (`cc`)
- CMake 3.16 or newer
- LLVM 17 or 18 with development files

On Linux Mint or Ubuntu:

```bash
sudo apt install build-essential cmake llvm-dev clang zlib1g-dev libzstd-dev
```

Check that your distribution installs LLVM 17 or 18.

## Build

```bash
cmake -S . -B build
cmake --build build
```

If CMake picks the wrong LLVM version, point it at the one you want:

```bash
cmake -S . -B build -DLLVM_DIR=$(llvm-config --cmakedir)
```

## Usage

```bash
./build/axms program.axms          # creates ./program
./build/axms program.axms -o app   # choose the output name
./build/axms program.axms --emit-llvm   # print the LLVM IR
```

Compiled programs are linked against a small runtime inside the `build/` folder, so keep that folder while compiling.

## Example

`hello.axms`:

```
CUE factorial(INT n) -> INT {
    IF (n <= 1) {
        RETURN 1;
    }
    RETURN n * factorial(n - 1);
}

FOR (i IN 5) {
    SAY("{i}! = {factorial(i)}");
}
```

```bash
./build/axms hello.axms && ./hello
```

```
[AXIOM] 0! = 1
[AXIOM] 1! = 1
[AXIOM] 2! = 2
[AXIOM] 3! = 6
[AXIOM] 4! = 24
```

## Language

- Blocks use `{ }` and statements end with `;`, so one statement can span several lines
- Static types, always written explicitly: `INT8`-`INT64`, `UINT8`-`UINT64`, `FLOAT32`, `FLOAT64`, `BOOL`, `CHAR`, `STR` (`INT` and `FLOAT` are 64-bit)
- No automatic conversions
- Constants with `!`, such as `INT! MAX = 10`
- `CUE` functions, with `-> VOID` for those that return nothing
- Lists such as `LIST(INT) a = [1, 2, 3];`, which can be nested, with `LEN`, `PUSH`, `POP` and `FOR (x IN a)`
- Dictionaries such as `DICT(STR, INT) d = {"x": 1};` with `HAS`, `REMOVE`, `LEN` and `FOR (key IN d)`
- Dynamic `STR` with `+`, `LEN`, `s[i]` and `STR(x)`
- Copies of texts, lists and dictionaries are independent and freed automatically
- `NULL` only for types marked `?`, checked before use
- `IF (..)` / `ELIF (..)` / `ELSE`, `WHILE (..)`, `FOR (..)`, `SWITCH (..)`
- `SAY(...)` with `{value}` inside text, and `SLEEP(seconds)`

The full rules are in [docs/v1.md](docs/v1.md).

## Project layout

```
src/         compiler (lexer, parser, type checker, code generation)
runtime/     functions linked into compiled programs
docs/        specification
tests/       example programs you can run
```

## Known limitations

- Very deep recursion crashes without a clear message.
- No classes or imports yet.
- `STR` values cannot be compared yet.
- Lists and dictionaries cannot hold `NULL` or be printed with one `SAY`.
- Dictionaries cannot be stored in lists, and dictionary values cannot be lists or dictionaries.
- CUEs cannot read top-level variables or constants.
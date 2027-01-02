# AXM Static

A statically typed, compiled variant of the AXM scripting language from Axiom-2D. The compiler is written in C++ and produces native executables through LLVM.

> **Status:** experimental (v3). The language may change.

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
- Lists such as `LIST(INT) a = [1, 2, 3];` with `LEN`, `PUSH` and `POP`
- Dictionaries such as `DICT(STR, INT) d = {"x": 1};` with `HAS`, `REMOVE` and `LEN`
- Lists and dictionaries can be nested in each other, compared with `==`, and printed with `SAY`
- `FOR (x IN collection INDEX i)` over lists, dictionaries and texts
- Dynamic `STR` with `+`, comparison, `LEN`, `s[i]`, and `{value}` interpolation in every `"..."`
- Conversions between numbers, `STR` and `CHAR`, such as `INT("42")` and `CHAR(65)`
- Bitwise operators `& | ^ ~ << >>`, and hex and binary literals
- Copies of texts, lists and dictionaries are independent and freed automatically
- `NULL` only for types marked `?`, checked before use
- `IF (..)` / `ELIF (..)` / `ELSE`, `WHILE (..)`, `FOR (..)`, `SWITCH (..)`
- Error handling with `ATTEMPT` / `OTHERWISE` and `FAIL("message")`
- `SAY(...)` and `SLEEP(seconds)`
- Methods such as `SPLIT`, `REPLACE` and `UPPER` for `STR`, and `SORT`, `FIND` and `JOIN` for lists
- `ENUM` types, such as `ENUM Color { RED, GREEN }`
- Top-level constants that every `CUE` can read, and `SHARED` variables that every `CUE` can change
- Ranges such as `FOR (i IN 1..5)` and `text[0..3]`, `++` and `--`, and `/* block comments */`
- Optional modules: `@LOAD <math>`, `<random>`, `<system>` and `<regex>`
- Default parameters, `NAMESPACE`, `TYPE(x)` and `x IS INT`
- `MAP`, `FILTER`, `REDUCE` and `SORT(cue)` on lists
- Text over several lines with `"""..."""`, raw text with `r"..."`, and `STR(x, 2)` for a fixed number of digits
- `**`, `??`, named arguments, `STEP`, and `FOR (key, value IN dict)`
- `PRINT` and `EPRINT`, negative positions, and `SUM`, `MIN`, `MAX`, `PAD_LEFT`
- `NAN` and `INF`, and ordering of lists and dictionaries with `<` and `>`
- An optional `CUE main(LIST(STR) args) -> INT` that receives the command line

The full rules are in [docs/v3.md](docs/v3.md).

## Project layout

```
src/         compiler (lexer, parser, type checker, code generation)
runtime/     functions linked into compiled programs
docs/        specification
tests/       example programs you can run
```

## Known limitations

- Recursion stops with an error after 200,000 levels, or earlier when the stack is nearly full.
- No classes or imports yet.
- CUEs can only use top-level variables marked `SHARED`.
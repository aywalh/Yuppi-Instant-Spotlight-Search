<picture>
  <source media="(max-width: 543px)" srcset="docs/readme/hero-s.svg">
  <source media="(max-width: 1279px)" srcset="docs/readme/hero-m.svg">
  <img align="top" src="docs/readme/hero.svg" alt="A tangled line sorts itself out and writes the word yuppi.">
</picture>

<picture>
  <source media="(max-width: 543px)" srcset="docs/readme/start-s.svg">
  <source media="(max-width: 1279px)" srcset="docs/readme/start-m.svg">
  <img align="right" src="docs/readme/start.svg" alt="">
</picture>

# Yuppi

Press two keys, type, Enter. Yuppi finds every app, file and folder on your
Windows PC. Free and open source.

[Download](https://github.com/aywalh/yuppi/releases/latest/download/YuppiSetup.exe) · [Search tricks](#search-tricks) · [Build it](#build-it)

<br clear="all">

<picture>
  <source media="(max-width: 543px)" srcset="docs/readme/keys-s.svg">
  <source media="(max-width: 1279px)" srcset="docs/readme/keys-m.svg">
  <img align="right" src="docs/readme/keys.svg" alt="">
</picture>

## Two keys

1. Get [`YuppiSetup.exe`](https://github.com/aywalh/yuppi/releases/latest/download/YuppiSetup.exe) and run it. No admin rights needed.
2. Press **Alt+Space** and type.

Don't want to install anything? Take
[`YuppiPortable.zip`](https://github.com/aywalh/yuppi/releases/latest/download/YuppiPortable.zip).

If another program already uses Alt+Space, Yuppi takes the next free
combination and tells you. Right-click the tray icon to pick your own.

The files aren't code-signed yet, so Windows may warn you the first time.

<br clear="all">

https://github.com/user-attachments/assets/4b527946-7bd0-415c-82aa-96a59dc2a429

<picture>
  <source media="(max-width: 543px)" srcset="docs/readme/find-s.svg">
  <source media="(max-width: 1279px)" srcset="docs/readme/find-m.svg">
  <img align="right" src="docs/readme/find.svg" alt="">
</picture>

## It's already on your PC

Apps from the Start menu and the Store, files, folders. Yuppi learns what you
open most and puts it on top. New files show up on their own.

Typed it wrong? `notpad` still finds Notepad. Right-click a result to rename,
copy or delete it.

<br clear="all">

<picture>
  <source media="(prefers-reduced-motion: reduce) and (max-width: 543px)" srcset="docs/readme/window-still-s.webp">
  <source media="(prefers-reduced-motion: reduce) and (max-width: 1279px)" srcset="docs/readme/window-still-m.webp">
  <source media="(prefers-reduced-motion: reduce)" srcset="docs/readme/window-still.webp">
  <source media="(max-width: 543px)" srcset="docs/readme/window-s.webp">
  <source media="(max-width: 1279px)" srcset="docs/readme/window-m.webp">
  <img align="top" width="100%" src="docs/readme/window.webp" alt="Someone types yuppi. The Yuppi window lists the app, a folder and four files.">
</picture>

<picture>
  <source media="(max-width: 543px)" srcset="docs/readme/fast-s.svg">
  <source media="(max-width: 1279px)" srcset="docs/readme/fast-m.svg">
  <img align="right" src="docs/readme/fast.svg" alt="">
</picture>

## About two milliseconds

We built our own search engine, just for this. A typical search through
4.26 million files takes about 2 ms. [See the numbers](#measured).

<br clear="all">

<picture>
  <source media="(max-width: 543px)" srcset="docs/readme/card-fast-s.svg">
  <source media="(max-width: 1279px)" srcset="docs/readme/card-fast-m.svg">
  <img align="top" width="100%" src="docs/readme/card-fast.svg" alt="2 ms, handwritten inside a glowing blue tunnel.">
</picture>

<picture>
  <source media="(max-width: 543px)" srcset="docs/readme/idle-s.svg">
  <source media="(max-width: 1279px)" srcset="docs/readme/idle-m.svg">
  <img align="right" src="docs/readme/idle.svg" alt="">
</picture>

## Then it sleeps

No CPU while you're not searching, and 24 MB of memory. The index is a file of
about 105 MB that Windows can drop from RAM whenever something else needs it.

<br clear="all">

<picture>
  <source media="(max-width: 543px)" srcset="docs/readme/card-idle-s.svg">
  <source media="(max-width: 1279px)" srcset="docs/readme/card-idle-m.svg">
  <img align="top" width="100%" src="docs/readme/card-idle.svg" alt="0% CPU and 24 MB, handwritten.">
</picture>

<picture>
  <source media="(max-width: 543px)" srcset="docs/readme/home-s.svg">
  <source media="(max-width: 1279px)" srcset="docs/readme/home-m.svg">
  <img align="right" src="docs/readme/home.svg" alt="">
</picture>

## Your files stay home

The index never leaves your PC. Yuppi goes online for two things: to ask GitHub
once a day if there's a new version, and when you pick "Search the web".

Updates install only after you click, and only if the checksum matches.

<br clear="all">

<picture>
  <source media="(max-width: 543px)" srcset="docs/readme/more-s.svg">
  <source media="(max-width: 1279px)" srcset="docs/readme/more-m.svg">
  <img align="right" src="docs/readme/more.svg" alt="">
</picture>

## Search tricks

- `tax 2025` finds names with both words, in any order
- `"tax 2025"` finds exactly this phrase
- `*.psd` or `ext:pdf` finds one file type
- `projects\ logo` matches the path too
- `folder: music` finds only folders
- `file: music` finds only files

## Keys

- **Enter** opens it
- **Ctrl+Enter** shows it in its folder
- **Ctrl+Shift+Enter** runs it as administrator
- **Ctrl+C** copies the path
- **Esc** clears, then closes

## Measured

Yuppi next to Everything, another file search for Windows:

- `e` 5.0 ms, Everything 28.5 ms
- `config` 2.1 ms, Everything 57.7 ms
- `visual studio` 1.9 ms, Everything 52.3 ms
- `*.pdf` 1.8 ms, Everything 12.7 ms
- `windows\system32` 6.1 ms, Everything 268 ms
- `screenshot` 0.4 ms, Everything 47.7 ms

Median of 50 rounds on a Ryzen 7 5800X, at most 50 results. Not a lab test:
Everything searched about 29% more items, and its time includes the call between
the two programs. Run `bench --compare` for your own numbers.

## Build it

C++20, no third-party packages. You need the Visual Studio 2022 Build Tools with
the C++ workload.

```
build.cmd
build\bench.exe --selftest
```

<br clear="all">

<picture>
  <source media="(max-width: 543px)" srcset="docs/readme/end-s.svg">
  <source media="(max-width: 1279px)" srcset="docs/readme/end-m.svg">
  <img align="right" src="docs/readme/end.svg" alt="">
</picture>

## Say yuppi

[Report a bug](https://github.com/aywalh/yuppi/issues)

[See what's new](https://github.com/aywalh/yuppi/releases)

[MIT License](LICENSE)

Made by [aywalh](https://github.com/aywalh)

<br clear="all">

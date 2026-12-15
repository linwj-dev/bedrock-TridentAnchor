# TridentAnchor

English | [简体中文](README.zh-CN.md)

TridentAnchor is a LeviLamina server mod that restores thrown tridents that sink into or fall through closed trapdoors when chunks reload. 

## Features

- Fixes a trident thrown at a trapdoor that “abnormally penetrates” the trapdoor and falls below it, caused by a low-level bug related to “chunk loading/unloading,” so that the trident is returned to the correct position.

## Requirements

- LeviLamina `26.60.x`
- Build toolchain: xmake + clang-cl (Visual Studio).

## Build

```powershell
xmake
```

The output goes to `bin/TridentAnchor/` (`TridentAnchor.dll` and `manifest.json`). 

## Install

Copy the whole `bin/TridentAnchor` directory into the server's `mods/` directory and restart the server.

## Behavior

- The mod only tracks thrown tridents loaded from chunk saves. It uses the vanilla `Pos` and `Motion` fields as a reference and skips tridents that were still moving appreciably when saved.
- Once the entity has entered the world and the relevant chunks are ready, the mod waits one server tick. It restores a trident only if it sank into or through the trapdoor's collision shape, or moved and became embedded in a block's collision shape. The original position must still be clear and supported by a closed, horizontal trapdoor.
- The mod tolerates small horizontal shifts. It skips tridents that move significantly sideways or move upward, as well as cases involving a moving block, the Loyalty enchantment, or an obstructed destination.
- Restoration runs on the server thread and is attempted at most once per load. The queue is bounded and stores weak references to entities. Entries are dropped if saved fields are invalid, entities are removed, or chunks fail to become ready in time.

This release leaves vanilla behavior in place if the trident was already below the trapdoor when saved or if the trapdoor remains open.

# BeastOfReincarnationFix
[![Patreon-Button](.forgejo/images/Patreon-Button.png)](https://www.patreon.com/Wintermance) [![ko-fi](.forgejo/images/Kofi-Button.svg)](https://ko-fi.com/W7W01UAI9)

**BeastOfReincarnationFix** is an ASI plugin for **Beast of Reincarnation** that can add ultrawide/narrower support, enable the console and more.

## Features
### General
- Enable developer console.

### Ultrawide/Narrower
- Support for any resolution/aspect ratio.
- Corrected FOV at any aspect ratio.

## Installation  
- Download the latest [release](../../../releases). 
- Extract the contents of the release zip into the game's binaries folder. (e.g. "**<GameFolder>\Binaries\Win64**" for Steam or **<GameFolder>\Content\BeastOfReincarnation\Binaries\WinGDK** for MS Store)

### Steam Deck/Linux Additional Instructions
🚩**You do not need to do this if you are using Windows!**  
- Open up the game properties in your launcher and add `WINEDLLOVERRIDES="dsound=n,b" %command%` to the launch options.

## Configuration
- Open **`BeastOfReincarnationFix.ini`** to adjust settings.

## Screenshots
| ![BeastOfReincarnation_32by9_gameplay](.forgejo/images/BeastOfReincarnation_32by9_gameplay.jpg) |
|:--------------------------:|
| 32:9 Gameplay |

## Credits
[Ultimate ASI Loader](https://github.com/ThirteenAG/Ultimate-ASI-Loader) for ASI loading.  
[mINI](https://github.com/metayeti/mINI) for ini reading.  
[safetyhook](https://github.com/cursey/safetyhook) for hooking.

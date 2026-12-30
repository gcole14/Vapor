# Vapor

One library for your Steam, Riot, Battle.net, Epic, EA, Minecraft and RSI (Star Citizen) games, with Steam friends and the Steam store. A native Windows app written in [Blood](https://blood-lang.org).

## Install

Download **[Vapor-Setup.exe](https://github.com/gcole14/Vapor/releases/latest/download/Vapor-Setup.exe)** and run it. You need Windows 10 (1809 or later) or 11, 64-bit. It installs for your account only, so it doesn't ask for an administrator.

The installer isn't signed yet, so Windows may show "Windows protected your PC". Choose **More info**, then **Run anyway**.

Vapor looks for a new version every two minutes. When there is one, **Update and restart** appears at the top of the window. Nothing is downloaded until you choose it.

## What it does

- **Home:** your last game, recent games and friends who are online.
- **Library:** finds installed games from all seven launchers and starts them, and lets you add standalone `.exe` games. With a Steam key it also lists games you own but haven't installed. Sort, filter (including **Has update**, **Never played**, and **Hidden games**), hide games, pick a random game, mark favourites and make collections. See it as covers (with hover Play/Favourite), as a list, or as a mosaic of everything installed with your most played games large in the middle.
- **Uninstall:** use the bin on a game in the library, or its **…** menu. Vapor asks first, then runs the uninstaller that the game's launcher registered with Windows.
- **Game pages:** screenshots (with fullscreen navigation, copy to clipboard, and Show in Explorer), achievements, install size, custom cover and backdrop artwork, hide toggle, and links to a game's files and settings.
- **Discover:** browse, search and read Steam store pages. Buying and installing happen in the Steam app.
- **News:** patch notes and news for your games, sales at the launchers, Epic's free games, discounts on your Steam wishlist, popular games on sale and new releases. Vapor follows the games you played last, plus League of Legends and Deadlock. Change that in **Settings › News**.
- **Downloads:** Steam downloads in progress, pending game updates (Steam, Battle.net and Minecraft: Java Edition) you can start from Vapor, and recently completed updates.
- **Apps:** install, open and uninstall other Windows programs from the maker of Vapor and friends. They are optional, and you can turn the page off in **Settings › General**.
- **Friends:** see who is playing what, join open lobbies and servers, and chat. The conversation is Steam's own web chat, shown inside Vapor.
- **Storage:** point at the drive icon beside Settings to see the room left on each drive, and click any drive to view its largest games.
- **Quick launch:** press **Ctrl+K** anywhere, type a name and press Enter to play, or right-click Vapor's system tray icon to launch recent and favourite games directly.

Vapor can also start with Windows, stay in the system tray when you close it, and tell you when a friend starts playing, a download finishes, a game is free or on sale, or a game you follow has an update. All of these are in **Settings**.

## Build

You need Windows 10 or 11 (x64) and:

- Blood 0.0.27
- LLVM 21.1.8 (`clang`, `lld-link`)
- Visual Studio Build Tools 2022 with the C++ tools and a Windows SDK

```powershell
.\build.ps1          # writes dist\Vapor.exe
.\build.ps1 -Test    # checks, lints and tests first
.\build.ps1 -Out C:\Temp\Vapor.exe    # writes somewhere else
```

Close Vapor before you build, because Windows won't replace a program that is running.

## Release

1. Set the new version in `package.blood` and `app/ui_settings.blood`, and describe it in `CHANGELOG.md`.
2. Commit and push.
3. Run `.\release.ps1 -Publish`. It tests and builds Vapor, makes the installer, and publishes both on GitHub.

Copies of Vapor that are open offer the update within minutes. Without `-Publish` the script only makes the files, in `dist`. It needs [Inno Setup 6](https://jrsoftware.org/isinfo.php) and, to publish, the `gh` command signed in to GitHub.

Each release carries `latest.json`, which gives the version and the installer's size and SHA-256. Vapor only runs an installer that matches them.

## Add an app

The Apps page shows what is in [`apps/apps.json`](apps/apps.json) on the `main` branch, so adding a program there reaches everyone without a new Vapor. It needs:

- `id`, and a square picture called `apps/<id>.png`
- `name`, `about`, and `needs` for what the PC must have, which may be left out
- `group`, an optional section heading on the Apps page (apps without one appear first)
- `repo`, the repository's name. It must be public.
- `owner`, the GitHub account it is in, if that isn't `gcole14`. Vapor only accepts the accounts in `MAKERS` in [`app/apps.blood`](app/apps.blood), so a new one needs a new Vapor.
- `installer`, the installer's file name in the newest release, where `{version}` stands for the version. The release's tag must look like `v1.2.3`.
- `key`, what the program is called in Windows' list of installed programs. For Inno Setup it is the `AppId` followed by `_is1`.
- `exe`, the program's file name in the folder it installs to
- or, for a suggested app that links to its website instead of installing through Vapor, leave out `repo`, `owner`, `installer`, `key` and `exe`, and set `url` to its `https://` address.

The installer must be made with Inno Setup and install without an administrator. Vapor runs it without questions and turns off all its optional tasks, such as starting with Windows. It only runs an installer that matches the size and SHA-256 that GitHub gives for it. Vapor doesn't update these programs, so each should do that itself.

## Connect Steam

1. Choose **Sign in with Steam**. You sign in on Steam's own page in your browser, and Vapor only learns your Steam ID.
2. In **Settings**, choose **Get a key**, create a Steam Web API key and paste it in. Steam doesn't share friends lists or owned games without one.

3. Open **Friends** and sign in once more, on Steam's page. This is for the chat. While it is open, friends can see you online.

Your friends list must be visible in your Steam privacy settings.

## Limits

- **Invites:** Steam has no public way for other apps to send a game invite. **Invite** copies a join link, or a store link when you aren't in a lobby, and opens the chat with that friend so you can paste it.
- **Join** appears only when a friend's game shares its lobby or server.
- **Riot, Battle.net, Epic, EA, Minecraft and RSI** have no public friends or owned-games service, so Vapor shows only what is installed. It knows when you last played those games only if you started them from Vapor. Java Edition and Star Citizen are the exceptions, because they leave that date on your PC.
- **EA:** Vapor finds games by the `installerdata.xml` that EA puts in each game's folder, and starts them through the EA app. EA games bought on Steam or Epic stay listed under that launcher.
- **Minecraft: Java Edition** opens the Minecraft Launcher, where you press Play. The launcher has no way for other apps to start the game directly. Bedrock Edition, Dungeons and Legends start straight away when they are installed from the Microsoft Store.
- **Star Citizen:** **Play** opens the RSI Launcher, where you choose Launch Game, because the launcher has no way for other apps to start the game. It also encrypts its list of games, so Vapor looks for the `StarCitizen` folder in the places the launcher's log names and in the usual ones on each drive. Test versions such as PTU are listed on their own.
- **Messages:** Steam has no approved way for other apps to send chat, so the conversation is Steam's own page and keeps Steam's look. Vapor only tells it which friend to open. It doesn't read what you write or receive. Unread marks come from the page's title and need the page to be in English.
- **Uninstalling:** Vapor never deletes a game itself. Epic can only uninstall from its own library, and Minecraft from Windows' list of apps, so Vapor opens those. Star Citizen is uninstalled in the RSI Launcher. Vapor opens Battle.net for games that Battle.net didn't register with Windows. It watches for 15 minutes for the game to go, and then updates the library.
- **News alerts** need Vapor to be running. It looks every 30 minutes. To keep it running after you close the window, turn on the system tray in **Settings**. The first look at each source is silent, so old news doesn't set off alerts.
- **Wishlist:** if it looks empty in Vapor, set **Game details** to Public in your Steam privacy settings. Games you save for later in Discover count as well.
- **Sales:** Steam announces its sales with dates. Epic has no public list of its paid sales, so Vapor reads Epic's prices from [CheapShark](https://www.cheapshark.com), in US dollars, and takes many new discounts at once as a sale. Sales at Battle.net, EA and RSI are noticed only when their own news says so, and EA only if you follow it. Riot has patch notes only.
- **Downloads** follows live download progress for Steam only, and can't pause, cancel or reorder. Steam reports its speed about once a minute, so Vapor estimates progress in between. Updates for Battle.net and Minecraft: Java Edition are checked against Blizzard and Mojang's public version lists and open their launchers to install.
- **Achievements and media** are for Steam games only. Steam keeps some of the achievement details on your PC, so a list can be incomplete.
- **Boys Night** is a private game. It only appears when it is installed, or when you enter its server's `https://` address in **Settings › Library**. Vapor then installs it, and looks for a newer version each time you press Play. The address is only saved in `settings.json` on your PC. Never put it in an issue, a commit or a screenshot.
- **Covers:** Riot games, Star Citizen, and the Java and Bedrock editions of Minecraft, use one official picture each. Battle.net, Epic and EA games that aren't in the Steam store show their icon.
- Store prices follow the country set in Windows.

## Where things are

Vapor keeps its files in `%LOCALAPPDATA%\Vapor`: `settings.json`, `steam-key.bin` (encrypted by Windows for your account) and `art` (saved covers) and `steam-chat` (the chat page's cookies and cache). **Sign out** clears the chat too.

Covers and store details come from Steam, Riot covers from Riot, Minecraft covers from Microsoft, and Star Citizen covers from Roberts Space Industries. News comes from the same companies' own sites and from Blizzard, EA and Epic, and Epic's discounts from CheapShark. The typeface is [Inter](https://rsms.me/inter/), under the SIL Open Font License.

| Path | What it holds |
|---|---|
| `app/state.blood` | Everything the app remembers, and how it changes |
| `app/effects.blood`, `app/main.blood` | Files, network, launching and the window loop |
| `app/scan_*.blood` | One scanner for each launcher |
| `app/removal.blood` | How each launcher uninstalls a game |
| `app/steam_web.blood`, `app/store.blood` | Steam sign-in, friends and store data |
| `app/news.blood`, `app/newsroom.blood` | Reading each news source, and choosing what to show and tell |
| `app/ui_*.blood` | The pages |
| `app/update.blood` | Finding a newer Vapor |
| `app/boys_night.blood` | Installing, updating and starting Boys Night |
| `host/vapor_update.c` | Downloading and checking the installers of both |
| `host/vapor_chat.c` | Steam's web chat, using Microsoft Edge WebView2 |
| `host/webview2/` | Microsoft's WebView2 1.0.4402.50 header and loader, with their licence |
| `host/vapor_host.c` | The Windows calls: HTTPS, sign-in listener, encryption, icons |
| `host/host_test.c` | Tests for the C code, which `build.ps1 -Test` runs |

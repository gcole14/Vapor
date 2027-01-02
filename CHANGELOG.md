# What's new

## 0.12.2

- Updated to Blood 0.0.30, bringing smoother mouse-wheel scrolling and UI runtime improvements, along with native Windows version metadata on `Vapor.exe`.

## 0.12.1

- **Apps** now groups programs into sections via an optional `group` field in `apps/apps.json`. **FastDeck** and **RiffLobby** sit at the top, with **Vampy**, **Switchblade** and **Blood Hex** grouped under **Blood apps**.

## 0.12.0

- **Apps** now includes **Switchblade** (by Anomaly, installable directly from GitHub) and **Blood Hex** (by Anomaly, linking to its beta download page on `anoma.ly`), alongside **RiffLobby** (by 31Sec).
- Added support for link-only suggested apps (`url`) in `apps/apps.json`, which show a **Visit website** button instead of **Install**.
- Vapor now accepts app installers from `31Sec` and `anomalyco` on GitHub, and updated the **Apps** wording to cover programs from Vapor's maker and friends.

## 0.11.0

- **Apps** is a new page with other Windows programs from the maker of Vapor. The first two are **Vampy**, a terminal, and **FastDeck**, for Elgato Stream Deck keys. They are optional: nothing is downloaded until you choose **Install**.
- Installed apps open and uninstall from the same page, and **Ctrl+K** finds them too. They stay out of your library, playtime and Mosaic.
- To hide the page, turn off **Settings › General › Apps page**.
- In narrower windows, the pages in the top bar show only their icons a little sooner than before.

## 0.10.1

- **Boys Night** now automatically uses its bundled cover and backdrop artwork from its install folder. Custom artwork chosen in **Manage** still takes precedence, and clicking **Reset** restores the official default.
- Updating **Boys Night** now immediately refreshes its cached icon, cover, and backdrop artwork.

## 0.10.0

- **Hide games** from your library, Home and Quick Launch from a game's **…** menu or **Manage** tab, and view or restore them under **Filter › Hidden games**.
- **Add custom games and custom artwork:** add any standalone Windows `.exe` (with optional launch arguments) from **Library › Filter** or **Settings › Library**, and choose a custom cover or backdrop image on any game's **Manage** tab.
- **Local playtime tracking & Playing now:** Vapor now tracks playtime for non-Steam games you launch from it—updating **Most played** and **Mosaic** sizing—and shows a live **Playing** badge while you're in a game.
- **Library upgrades:** hover over any cover to **Play** / **Update** or toggle **Favourite**, filter by **Has update** or **Never played**, click the shuffle icon to pick a random game, and click any drive in the top-bar storage popover to jump straight to its largest games.
- **Quality of life:** the **Friends** tab now shows an unread badge, the system tray right-click menu lists your recent and favourite games for quick launch, Vapor remembers your window position, size and library sort, and the screenshot lightbox supports Left/Right navigation, **Copy image** and **Show in Explorer**.

## 0.9.0

- The library has a new view, **Mosaic**, that shows all your installed games at once. The ones you play most are large and in the middle, the rest smaller and around them. Choose it next to Covers and List, or in **Settings › Appearance**.
- Covers in the library now have the game's title below them.
- Vapor can install, update and start **Boys Night**, a private game. Nothing about it shows unless it is installed or you enter its server's address in **Settings › Library**.

## 0.8.0

- Vapor now alerts you when an installed game has an update waiting (for Steam, Battle.net and Minecraft: Java Edition), and clicking the notification opens **Downloads**.
- **Downloads** now shows a badge in the top bar when updates or downloads are waiting, separates **Updates available** from **Up next**, and lets you start or resume updates directly from the app.
- Cover cards, library list rows, Home, game pages and **Ctrl+K** now show when a game has an update available and offer an **Update** button.

## 0.7.0

- **News** is a new page with updates and patch notes for your games, launcher sales, free games, popular games on sale and new releases. League of Legends and Deadlock are followed from the start. Choose others in **Settings › News**.
- Your Steam wishlist is there too, with what is on sale now.
- Vapor can tell you about free games at Epic, launcher sales, wishlist discounts, patch notes and popular games. Turn each one on or off in **Settings › Notifications**.

## 0.6.0

The first release.

- One library for Steam, Riot, Battle.net, Epic, EA, Minecraft and RSI (Star Citizen) games.
- Start, sort, collect and uninstall your games from one place.
- Sign in with Steam to see what friends are playing, join them and chat.
- Browse the Steam store, and follow Steam's downloads.
- Vapor keeps itself up to date: when there is a new version, choose **Update and restart**.

# Help and troubleshooting

## Reporting a problem

Right after the problem happens, without closing the app, open **Settings › Share diagnostics** (or **Share diagnostics** at the bottom of the stream menu, if you're mid-stream) and attach the file to a [GitHub issue](https://github.com/reefbarman/iPlay5/issues/new). **Report a problem on GitHub** in the same section opens a new issue.

On the disconnect screen, **Copy Connection Logs** copies the latest attempt with the build, commit and elapsed time. For PSN connections, it includes the registration, Session Request, CTRL and DATA results without including addresses, console identifiers or credentials. Paste it into your bug report if the connection fails.

If the log ends at **PSN session start**, look for **PS5 start command**. Each attempt shows the curl result, HTTP status and whether the app sent the command. After a connection failure before sending, iPlay5 can try once more. If the whole command was sent but the reply was lost, iPlay5 waits for the selected PS5 to join and provide its registration data. **Console start confirmed** means it received both events.

If the log ends at **CTRL holepunch**, check the UDP candidate summary. It shows how many candidate paths the console advertised and whether any datagrams arrived. If the log reaches **Session request HTTP**, the control tunnel opened. The HTTP status and application reason on that line describe the console’s response.

After the DATA holepunch succeeds, **Media negotiation** marks the first attempt to start audio and video. **Stream Takion handshake**, **Stream BANG reply** and **Stream parameters (STREAMINFO)** show which reply iPlay5 received or timed out waiting for. **Stream connected** means the console and iPlay5 finished negotiating the stream.

The report is plain text, so you can check it before sending. It has the app version, your phone model, screen details, connected controllers, settings and the app's logs since it was opened. IP and MAC addresses, keys, account IDs, console names and remote addresses are removed.

## Controller problems

Open **Settings › Controller › Controller Test** to see exactly what iPlay5 reads from your controller and to try its rumble, haptics, trigger effects and lights. See [Controller Test](controllers.md#controller-test).

On iOS 27, if the Home button opens the Game Overlay instead of the PS5 menu, see [The PS button](controllers.md#the-ps-button).

## Stutter or lost video

- Turn on **Stats** (Settings › Display) to see bitrate, ping and loss.
- Run **Optimise connection** from the stream menu while playing something busy.
- Try **Smooth network hiccups** (Settings › Network).
- Use 5 GHz or 6 GHz Wi-Fi with the PS5 on Ethernet, especially above 100 Mbps.

See [Connection](connection.md) for details.

## Frame capture

Settings › Debug › Frame capture button. Off by default.

Adds a button in the bottom-left corner of the stream that saves the last couple of seconds of frames, real and generated, to **Files › On My iPhone › iPlay5 › Frame captures** (**On My iPad** on iPad). It's for reporting [frame generation](picture.md#frame-generation) problems. It uses up to about 800 MB of memory while on, so leave it off otherwise.

## Known limitations

- **Up to 1080p60.** That's the PS5's Remote Play limit.
- **PSN internet play is experimental.** The PSN build can connect away from home using the account on your PS5. See [Playing away from home](consoles-and-setup.md#playing-away-from-home).
- **One controller.** Local co-op with several controllers isn't supported.
- **Stereo audio.** PlayStation 3D Audio isn't available to Remote Play apps.

- **Not on the App Store.** Free Apple ID installs need refreshing every 7 days, which SideStore and AltStore do in the background.

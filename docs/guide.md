# Zvukopis user guide

*How to record, listen and look after your moments*

Zvukopis is a pocket recorder for sonic moments. A moment is a recording: the sound of here and now, kept with its time, a waveform and a tag. This guide covers the whole device.

## Parts and controls

1. **The side switch.** The rocker on the left edge. Move it up or down to choose, press it in to confirm the choice, and hold it in for more options. This is the main controller of the device.
2. **The microphone.** A small hole at the bottom of the device, to the left of the USB-C port. Zvukopis records through it, so keep it uncovered while you record.
3. **The USB-C port.** The socket in the middle of the bottom edge. It charges the battery, and it connects Zvukopis to a computer: for installing the firmware, and for using Zvukopis as a card reader or as a USB microphone.
4. **The microSD card slot.** The slot at the bottom of the device, to the right of the USB-C port. Push the card in until it clicks. The moments are kept on the card, and so are the documents of the library.
5. **The Settings button.** The small button on the right side of the device marked with a cog icon on the case. Press it to open Settings, and press it again to leave.
6. **The Sleep button.** The small button on the right side of the device marked with a moon icon on the case. It is placed above the Settings button.

The button guide at the bottom of every screen says what the switch does right there: "Up or down", "Press in" and "Hold in". Once you know your way around, you can turn it off in Settings > *Button guide*, which leaves that space to the screens themselves. The two pointers on the sleep screen, which show how to wake Zvukopis and how to start a quick record, are turned off with it.

## The main screen

The top line shows the date and time, whether the SD card is in, the battery and whether it is charging. The second line counts your moments and says how much recording time is left on the card. The three small buttons at its right end open the ultrasound mode, the text library and the calendar.

Below that is the list: *New recording* first, then your moments, newest on top, each with its time, length and waveform. The list always opens on *New recording*, so one press of the side switch is enough to start a recording.

_Now and then the whole screen redraws itself, although nothing on it has changed. That is the e-paper cleaning itself, and it is normal: it happens a little while after waking, during long playback and every few pages in the library. When Zvukopis starts or goes to sleep, and once in a long while in between, it cleans itself more thoroughly, and the screen flashes black and white for a moment._

## Recording

To start a recording, press the side switch in on *New recording*. The screen then shows that Zvukopis is recording and when the recording started. Press the switch in again to stop, and the new moment appears at the top of the list.

The microphone is positioned at the bottom of the device, next to the USB-C port.

A recording can run for up to six hours with an SD card in. Without a card the moments live in memory only, which holds about half a minute, and they are gone when the device restarts or is switched off. The list holds up to 500 moments; at 500 it says *list full* and nothing is recorded until some are deleted or moved off the card.

The screen keeps still while recording, because the panel's refresh interference is faintly audible to the microphone.

**Mic gain** sets how much the microphone's signal is amplified, and you find it in Settings. *Auto* follows the loudness of the environment and is right for most things; a fixed value from 18 to 54 dB is better for a sound you know, such as a concert or a quiet night.

Zvukopis can **normalize** a recording once it is saved: the whole recording is made louder by one amount, so that its loudest point sits just below the loudest a file can hold (at -0.5 dBFS). A quiet recording is raised by 30 dB at most, because beyond that it would mostly be the microphone's own hiss. It happens in the background, and you can record and listen meanwhile. It needs as much free room on the card as the recording takes. This is off at first: you turn it on under *Normalize recordings* in Advanced settings, or you normalize a single moment from its menu.

## How Auto gain works

Auto gain is deliberately simple, and it is not a limiter. It moves the microphone gain in steps while a recording runs, and it only ever reacts to what it has already heard.

- It starts a recording at the gain the last one ended on (36 dB the first time after a restart), and it can go from 18 to 54 dB.
- Sixty times a second it looks at the loudest sample of the last 16 milliseconds. If that came within 3 dB of clipping (the point where a sound is too loud for the recorder and comes out distorted), the gain steps down at once: by 3 dB while it is below 30 dB, by 6 dB above. The loud sound stays in the recording, a little softer from that instant on.
- If everything stays below a tenth of full scale (-20 dB) for one and a half seconds without a break, the gain starts climbing, steadily, about 3 dB per second, faded by the codec itself so there are no steps to hear, until a sound holds it or it reaches the top. A single louder sound in that time starts the count again, so the gain climbs only in a true lull.
- At any level in between, the gain stays where it is.

The step down is instant on purpose: it is there to stop clipping, and the loud sound covers it. The changes are kept in the file as recorded. Each file says in its header which gain it ended on, marked *auto*. For music, for anything where the dynamics matter, or for comparing one recording with another, set a fixed gain instead: the level then stays put, and clipping is the signal to choose a lower one next time.

## Quick record

If Zvukopis is asleep in your pocket and you want to quickly start recording, hold the side switch in for about a second. The recording screen comes up and the recording starts right after it, about two seconds from the press. A short push is ignored. Press in again to stop; the moment is on the list like any other.

## Listening

To listen to a moment, move to it in the list and press the side switch in. It plays through the small speaker at the back of the device, and a playhead runs along the waveform. Press in again to stop.

While it plays, hold the switch up or down and the speed changes like a tape reel: up is faster, down is slower, and past standstill the sound runs backwards. Let go and it eases back to normal, or, if you prefer, the speed stays where you left it and a tap of the switch brings it back. How far the speed can go (up to six times, or never above normal), how quickly it changes, and what happens when you let go are all set under *Varispeed* in Advanced settings, on the device or on the web interface.

You can also change the speed and the volume by tilting the device. While a moment plays, hold the Settings button and tilt: to the right the sound runs faster, to the left it slows down, stops and then runs backwards; tilted forward it gets louder, and tilted back it gets quieter. The way you hold the device when you press the button counts as the middle, and within ten degrees of it nothing changes. When you let go of the button, the volume returns to normal, and the speed behaves as it does after the switch. A short press of the Settings button still opens Settings. What each tilt does, which way round it works, how far you have to tilt and how loud it can get are set under *Tilt control* in Advanced settings.

## What else you can do with a moment

Hold the switch in on a moment to open its menu, which is titled with the moment's number.

- **Tag it.** The first entries are the tags: sound, music, note, biophony (the sounds of living things) and anthropophony (the sounds people make), unless you renamed them or added your own on the web interface (up to twelve; with many, the list scrolls). A tag helps you find the moment later; it does not mean the recording is about that. Choosing the same tag again removes it.
- **Frequency analysis.** This opens a spectrogram of the whole moment: a picture of the sound in which time runs from left to right, frequency from 0 kHz at the bottom to 48 kHz at the top, and darker ink means a louder sound. Up and down step through four contrast levels, and pressing in plays the moment with a playhead on the picture. Hold in for more: the spectrum (an FFT graph, which shows how loud each frequency is on average over the whole moment), a scale of 0 to 24 or 0 to 12 kHz (which suits birdsong and speech, and stays until you change it), or the way back to the moments.
- **Normalize.** Raises the moment's level in the way described under Recording. A moment that has been normalized shows *Normalized* here, and nothing more is done to it.
- **Delete.** Zvukopis asks you to confirm first, because deleting takes the file off the card and cannot be undone.
- **Cancel.** This closes the menu without changing anything. Holding the switch in again does the same.

## The calendar

To open the calendar, move up from *New recording* to the calendar button and press in. Every day with moments is marked with dots, one for each moment and four at most, and under the month you can read how many moments the chosen day has and how long they are in total. The calendar needs the clock: a moment recorded while the clock isn't set has no date and no day, and the calendar says so. Up and down move between the days that have moments, and pressing in opens a day and shows only that day's moments; you can play them, or hold the switch in on one for its menu, as on the main screen. To leave a day, move up to *Back* at the top of the screen and press in. In the calendar itself, holding the switch in takes you back to the main screen.

## The library

Zvukopis can also be used as an e-reader. Put Markdown (.md) or plain text files (.txt) into the `/doc/` folder on the card, or upload them on the web interface, and they appear in the library. To open it, move up from *New recording* to the book button next to the calendar and press in. With a card in, this guide is always in the library: it comes with the firmware, which keeps its own copy in that folder and puts it back as it was at every start. Pick a document and read: up and down turn the pages, and holding the switch up or down turns them faster; press in goes forward, and holding in returns to the library. Each document opens where you left it.

Headings, paragraphs, quotations, lists, italics and bold are laid out; the text is shown in plain ASCII, with typographic quotes and dashes in their plain forms. A few accented letters lose their accent, and other letters and signs outside plain English show as question marks. Files can be up to half a megabyte, and the first heading becomes the title of the book.

## Listening to ultrasound

The microphone also picks up sounds too high for our ears, up to 48 kHz, and Zvukopis can turn them into sounds you can hear, live, through its speaker. Bats are the best known example, but jingling keys, some insects and many power supplies are worth trying too. To open this mode, move up from *New recording* to the first of the three small buttons at the top and press in. There are two ways of listening, and the Settings button switches between them. Holding the side switch in returns to the main screen.

- **Heterodyne.** This works like tuning a radio. You choose a frequency, and Zvukopis moves the sounds around it, up to 5 kHz on either side, down to where our ears can follow. What you hear is the difference between the sound and the chosen frequency: tuned to 40 kHz, a sound at 42 kHz is heard as a tone of 2 kHz, one at 41 kHz as a tone of 1 kHz, and one at exactly 40 kHz goes silent. Sounds further away than that are not heard, so you have to look for them.
- **Time stretching.** Zvukopis waits for a sound above 12 kHz, catches a short piece of it and plays it back slower, which also makes it lower. Up and down choose how many times slower: 5, 8, 10, 15, 20 or 30. At 10 times, a bat calling at 40 kHz is heard at 4 kHz. The playback takes a second and a half, and nothing new is caught until it ends.

**Changing the frequency.** In the heterodyne mode, move the side switch up or down: each press is 1 kHz, between 12 and 46 kHz, and holding it moves faster. The sound follows at once, the number on the screen about half a second later. If you don't know where to start, try 40 kHz and move slowly up and down until the sound is clearest. When its tone drops lower and lower as you turn, you are getting close to its real frequency, which you can then read from the screen.

**Ultrasound gain.** This mode has its own gain, in Advanced settings, so you can change it without changing how your recordings are made. With *Auto*, which is how it starts, faint sounds are made louder and loud ones softer, and only the sounds you hear in this mode count: speech nearby doesn't turn the bats down. In time stretching, every caught piece is brought to about the same loudness, with *Auto* or without. Choose a fixed gain if you want to compare how loud sounds are in the heterodyne mode. If the speaker starts to howl because the microphone hears it, choose a lower fixed gain.

**Recording what you hear.** Press the side switch in to start a recording, and press in again to stop it. It records exactly what comes out of the speaker, not the ultrasound itself, so you can play it on any device. While it records you can still change the frequency or how many times slower, and switch between the two ways of listening. The recording appears in the list as an *Ultrasonic moment*, and its file on the card has *ultrasonic* in its name.

A scheduled recording interrupts the listening, but not a recording you are making here: it waits until that one ends, and then runs for what is left of its time. When no button is pressed for half an hour and nothing is being recorded, Zvukopis goes to sleep.

## Your own quotes

The quote on the sleep screen comes from a file that you can change, so that Zvukopis shows the words you want to be reminded of. The file is called `quotes.md` and lies in the `/doc/` folder on the card, next to your other documents. Zvukopis writes it there the first time, with the quotes by Pauline Oliveros that it comes with. A Zvukopis that has never been woken shows a short introduction instead of the quote, with a link to this guide. After the first wake it shows quotes, and *Reset settings* brings the introduction back.

1. Get to the file. Either take the card out and put it in a computer, or connect Zvukopis with the USB cable and choose *USB card reader* in Settings. Open `doc/quotes.md` in any plain text editor.
2. Write your quotes. Every paragraph is one quote, and paragraphs are separated by an empty line. If you want a name under a quote, add a line that begins with two dashes. What follows a comma in that line is set smaller, which suits the title of a book.
3. Save the file and eject the card. From then on Zvukopis picks one of your quotes at random each time it goes to sleep.

A file with two quotes looks like this:

> The first quote, as long as a few lines.  
> -- Its author, The book it is from
>
> A second quote, with no name under it.

Headings, and lines that begin with a `>` sign, are notes for you and are never shown. Keep to plain English letters, as in the library, and keep a quote short enough to fit the screen: about three hundred letters is the most that reads well. You can also upload a changed `quotes.md` on the web interface, where it replaces the old one. If you delete the file, Zvukopis writes the original quotes again.

## Sleep and battery

To put Zvukopis to sleep, hold the Sleep button for a second. The screen shows a quote about listening by Pauline Oliveros and the device uses almost no power; it wakes the same way. It also goes to sleep by itself after five minutes without use, though never while it records or plays. A scheduled recording starts by itself even while Zvukopis sleeps, and holding the side switch in wakes it for a quick record. The quotes are yours to change, see "Your own quotes".

The battery charges whenever the USB cable is plugged in; the lightning mark in the top line shows it. When Zvukopis is asleep, the lightning mark is in the top line of the sleep screen too, next to the percentage. After a few minutes of charging the line also says about how long the battery still needs, for example *1h 20m to 100%*; Zvukopis works that out from how fast the percentage rises, so it is an estimate. The mark goes away when you unplug the cable. On battery, the percentage on the sleep screen is brought up to date each time it has dropped by five points. A full battery lasts for days of ordinary use. During testing, we have found that the pure recording time is at least 35 hours. When the battery is nearly empty (about 3 %), Zvukopis saves a recording that is running, says so on the screen and switches itself off. Once you plug in the USB cable, it starts again by itself and charges. In the cold a battery's voltage drops although its charge is still there, which would make the percentage fall too early; Zvukopis measures its own temperature and holds the shown percentage steady while it is cold. Even so, a cold battery can be empty sooner than the number suggests, so keep Zvukopis in an inner pocket on a winter walk. A battery that has run completely empty also stops the clock. The screen then says *Clock not set* where the date and time usually are, and the clock has to be set again: with *Sync clock* in Settings, on the web interface, or with the *Set the clock* button on the project page.

If Zvukopis ever stops responding, hold the Sleep button for ten seconds: it restarts. Nothing on the card is lost; a recording that was running keeps all but its last few seconds.

## The web interface

The web interface is a page that Zvukopis itself offers over Wi-Fi, to a phone or a computer: on it you can record remotely, download your moments and change the settings. To start it, open Settings and choose *Web interface*. The screen shows the address and a QR code for it; on a phone or computer on the same Wi-Fi, scan the code or open the address as shown. The address ends in a key, a new one every time the web interface starts, so the page opens only for someone who can see the screen.

**The first time**, when Zvukopis knows no Wi-Fi network yet, it makes its own. Select *Web interface* in Settings, scan the code on the screen with a phone camera, join, and the page opens by itself. Choose your Wi-Fi network there and enter its password. From then on Zvukopis joins that network when you start the web interface. *Web interface on own hotspot* makes its own network on purpose, for a field without Wi-Fi.

The page has two tabs.

**Recording.** This tab has a big Record button, a choice of the length after which the recording stops by itself, and the mic gain. Below them are the calendar of days with moments and the moments themselves, each of which can be played, downloaded or deleted. *Download all* saves every moment as WAV files in one ZIP, in a folder per day, which is the way to back Zvukopis up; a day chosen in the calendar can be downloaded on its own. One ZIP holds up to 4 GB, a little over six hours of recordings; when there is more than that, the page offers the days one at a time.

**Settings.** This tab is where recordings are scheduled: each one has a date, a time and a length, it can repeat every day or at intervals, and Zvukopis wakes up for it. Under the form, a sentence says what you have set up, for example *Records for 1 minute every 2 hours*, with the first and the last time and the number of recordings. The tab also holds the tags with their names and icons (you can add more, up to twelve, or remove the last one), varispeed, the clock and the time zone, the library (where you upload and remove documents) and the Wi-Fi networks Zvukopis knows.

The web interface stays on until you press the side switch in on the device, or until ten minutes pass with nothing done on the page; a recording that is running keeps it on. Wi-Fi uses some battery and can add a little noise to a recording made meanwhile.

## The SD card

Moments are ordinary WAV files (96 kHz, mono, 16-bit) in a folder per day:

> moments/2026-10-28/2026-10-28T10-12-27_nature.wav

The time goes `YYYY-MM-DDTHH-MM-SS`: it uses dashes, because FAT names cannot hold colons, and the tag goes at the end. Each file carries a Broadcast Wave timecode of when it started, so an audio editor can place it on the timeline at the right time of day.

**USB card reader.** With the USB cable in a computer, Settings > *USB card reader* turns Zvukopis into a card reader: the card appears on the computer, and you can copy moments off or documents on. Eject the drive on the computer when you are done and Zvukopis restarts into its main screen by itself (pressing the side switch in does the same; eject first, or the computer may not have finished writing).

**Big files.** For long recordings, take the card out and use an external card reader. Wi-Fi and the USB card reader above are not very fast: an hour of recording is about 700 MB, which takes a quarter of an hour over USB and longer over Wi-Fi.

**Formatting.** Cards over 32 GB come formatted as exFAT, which Zvukopis cannot read. Zvukopis says so in Settings and offers *Format SD card* there, which makes the card FAT32. Formatting erases everything on the card, so copy off what you want to keep first.

## USB microphone

With the USB cable in a computer or a tablet, Settings > *USB microphone* turns Zvukopis into a microphone for it: it appears as "Zvukopis microphone", mono, 16-bit, 96 kHz, with nothing to install (macOS, Windows 10 and later, Linux and iPadOS have the driver; Android phones vary). Up and down on the side switch set the mic gain, with *Auto* as the last step down, and the gain chosen here stays as the mic gain for recordings too. On a Mac, set the input to 96 kHz, 16-bit in Audio MIDI Setup; at another setting the recording comes out wrong. The screen holds still while the microphone is on, because a refresh is heard in it, so it redraws only when the gain changes. Press the side switch in to leave; Zvukopis restarts.

## Settings, in order

- **Mic gain.** Sets how much the microphone's signal is amplified: *Auto*, or a fixed value from 18 to 54 dB in steps of 6 dB. A low value suits loud sounds and a high one quiet sounds.
- **Scheduled recordings.** Opens the list of the recordings that are planned; the clock has to be set for them. *Schedule a recording* adds one: you set its day, its time, its length and whether it happens once, every day or at intervals. To change a value, press in on it, move the switch up or down (holding it goes faster) and press in again; when everything is right, choose *Save*. In the list, pressing in on a planned recording lets you change it, and holding in removes it; Zvukopis asks first. Recordings can also be scheduled on the web interface, where the time can be set to the second.

  With *Repeat* set to an interval (every 5, 10, 15 or 30 minutes, every hour or every 2 hours), Zvukopis makes a short recording again and again, and a row named *For* sets for how long this goes on, from 1 hour to 7 days. For example, 1 minute every 15 minutes for 24 hours makes 96 recordings, and the day and the time you set are those of the first one. This is a common way to sample the sound of a place over a longer time, for example to work out acoustic indices from the recordings afterwards. Each recording has to be shorter than the interval. Zvukopis sleeps between the recordings, and its sleep screen says how often it records and until when.

  Such a series can be merged into one moment, a timelapse. Set *Merge* to *After the last recording* (on the web interface, tick *merge after the last recording*), and when the last recording is done, Zvukopis joins them all in order into one new moment named *Timelapse*: 1 minute every hour for 24 hours becomes one moment of 24 minutes. The single recordings of the series are then removed; recordings that you make yourself in the meantime are not touched. At each join the sound fades out and in for a few milliseconds, and the file carries a marker there with the time of that recording, which sound editors such as Reaper can show. With *Auto* mic gain the loudness can step from one recording to the next, because each was recorded at the gain that suited its hour; a fixed mic gain avoids that. A timelapse can be six hours long at most; a longer series is left as single recordings.
- **Web interface.** Starts the web interface on your Wi-Fi network, so that a phone or a computer on the same network can open its page. When no known network is in range, it starts on its own hotspot instead.
- **Web interface on own hotspot.** Starts the web interface on a network that Zvukopis makes itself, for places without Wi-Fi.
- **Sync clock.** Sets the clock from the internet, over Wi-Fi. Zvukopis also does this by itself at start-up when its clock was lost (the battery was empty or unplugged) and it knows a Wi-Fi network. The time zone is Central European until you set another one, on the web interface or with the *Set the clock* button on the project page.
- **Button guide.** Turns the hints at the bottom of the screens on or off. The hints say what the side switch and the two buttons do on the screen you are looking at.
- **Advanced settings.** Opens eight more settings, which most people never need to change. They are the next eight in this list.
- **Varispeed.** Sets how the playback speed behaves when you hold the switch up or down: the top speed (1, 2, 3, 4 or 6 times; at 1 the sound never runs faster than normal, so the switch only slows it down and turns it backwards), the ramp (how quickly the speed changes) and whether letting go brings the speed back to normal or keeps it.
- **Tilt control.** Sets what tilting the device does while you hold the Settings button during playback. Each press on a row moves it to its next value: what tilting sideways changes (the speed, the volume or nothing) and which way is faster or louder, the same for tilting forward or back, the angle at which the effect is whole (30, 45, 60 or 90 degrees), the curve (gentle at first, even, or quick at first) and the loudest volume (2, 4 or 8 times).
- **Ultrasound gain.** Sets how much the sounds are amplified in the ultrasound mode: *Auto*, or a fixed value from 18 to 54 dB in steps of 6 dB. It doesn't change your recordings.
- **Normalize recordings.** Turns the normalizing of new recordings on or off; it is off at first. With it on, each new recording is raised to -0.5 dBFS, by 30 dB at most.
- **Sleep screen.** Chooses what the sleep screen shows. At first it has a line at the top with the name and the battery. You can hide it, and then the sleep screen shows only the quote, without the battery. A scheduled recording is announced either way, in a line of its own that says when Zvukopis will record.
- **Anonymous mode.** For recordings that must not tell when they were made. It is off at first, and every recording then carries, inside its file, a description which sound editors show (that it was made with Zvukopis, the name of the moment, the mic gain, the date and time), and the date and time are also in the name of the file and of its folder. With anonymous mode on, a new recording is saved as a plain WAV file that holds the sound and nothing else. It goes to the folder *anonymous* in *moments* on the card, named by a number only (0001.wav, 0002.wav and so on), and the card's own record of when a file was made says 1 January 1980 for it. Zvukopis lists these recordings as *Anonymous moment 1*, *2* and so on, above the others and without a date; they can't be tagged, and they are not shown in the calendar. A scheduled series recorded in this mode is not merged into a timelapse. Recordings made earlier are not changed. The sound itself can still tell something, a clock striking or a voice saying the date, and the mode does nothing about that.
- **Speaker sound.** Chooses how the moments sound from the speaker; each press moves to the next of three. *Optimized sound*, which is how it starts, evens out the speaker's own uneven response and lifts the lowest notes that the speaker can still play, so that the sound is fuller. *No EQ* plays the sound as it is. *Performer mode* also plays the sound as it is, but as loud as the speaker goes without distorting, for playing moments to other people; the loudest parts are held back a little to make that possible. None of this changes your recordings, and the ultrasound mode sounds the same in all three.
- **Speaker sweep.** Plays a tone from the speaker that rises from 50 Hz to 47 kHz in 10 seconds, after a second of silence. It is there for measuring the speaker with a measurement microphone, and it always plays without any correction.
- **USB card reader.** Turns Zvukopis into a card reader, so that the SD card appears as a drive on a computer connected with the USB cable.
- **USB microphone.** Turns Zvukopis into a microphone for a computer or a tablet connected with the USB cable.
- **Format SD card.** Formats the card as FAT32, which a card over 32 GB needs before Zvukopis can read it. Formatting erases everything on the card, so Zvukopis asks first.
- **Firmware update.** Shows which firmware version Zvukopis is running and how to install the newest one: a code to scan, which leads to the project page, and three steps to follow.
- **Reset settings.** Makes Zvukopis forget the Wi-Fi networks, the tags, the schedule, the gain and all its other settings, and then restart; it asks first, and the moments on the card stay. Use it before you hand Zvukopis on to someone else, because until then its saved Wi-Fi passwords are still in it.

Hold the side switch in, or press the Settings button again, to leave.

## Troubleshooting

- **The screen says it is asleep.** Hold the Sleep button for a second to wake Zvukopis up.
- **Nothing happens at all.** Hold the Sleep button for ten seconds to restart.
- **"No SD card" with a card in.** Push the card in until it clicks. A card put in while Zvukopis is on is not noticed at once: Zvukopis looks for it when you open Settings, start a recording or play a moment. A card over 32 GB has to be formatted first; see "Formatting" under "The SD card".
- **The web page does not open.** Make sure the phone or computer is on the same Wi-Fi as Zvukopis, and use the first address shown on the screen, the one made of numbers, complete with the key at its end. The second address, which has a name with .local in it, does not work on every network. The key is new at every start, so a page left open from an earlier start has to be opened again at the new address. Also, the web interface runs only while its screen is up on the device.
- **A recording sounds faint or distorted.** The mic gain was probably fixed at a value too low for the sound (faint) or too high (distorted). Set it back to *Auto* in Settings.
- **The whole screen flashes black and white.** That is the e-paper cleaning itself, see "The main screen". It is normal.
- **The screen is slow in the cold.** Under about ten degrees Celsius a full change of the screen takes five seconds and more, and near freezing it may lag far behind. Recording carries on regardless, so give it time before pressing again. Also keep the screen out of direct sun and hot cars: the panel is made for temperatures up to 50 degrees Celsius.
- **The screen is broken.** The screen can be replaced. Waveshare and its distributors sell it as a separate part, under the code 31738.
- **Something else is wrong, or something is missing.** Tell us at github.com/LOM-instruments/zvukopis/issues, where you can report a problem or suggest a feature. Please say which firmware version you have; *Firmware update* in Settings shows it. Neither Jonáš Gruska nor LOM gives any guarantee for this project: you use it at your own responsibility. We read every request, but we do not promise to build every feature that is asked for.

---

*Zvukopis is open source: github.com/LOM-instruments/zvukopis. The newest firmware is always on the project page, zvukopis.lom.audio, which installs it from the browser.*

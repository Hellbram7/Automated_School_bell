​1. Live System Status Bar

​Located right at the top of the dashboard, this zone gives administrators an instant health check of the hardware without digging into menus.

​RTC Live Clock Display: Shows the exact current time (HH:MM:SS) and date fetched from the DS3231 RTC module. It serves as the master reference so staff know if the system clock matches the school's master time.

​Active Profile Badge: A prominent label displaying the currently loaded operational schedule (e.g., Summer Profile, Winter Profile, or Exam Mode). 

​Mute Status Indicator: A visual warning icon (a red slashed speaker) that lights up if the hardware audio amplifier is currently forced into deep silence, overriding all scheduled events.

​Storage Health Monitor: Displays whether the Micro-SD card is cleanly mounted (Online / Offline) and how much file space is remaining for audio tracks. 

​2. Dynamic Schedule Manager (/api/add-bell, /api/delete-bell)

​This is the core interactive piece of the dashboard where the daily timetable is viewed and manipulated.

​Chronological Timetable Table: A clean, auto-sorted grid displaying all active alarms for the current profile. 

​Time Column: Displays the exact trigger point in 12-hour or 24-hour formatting.

​Event Label: The custom name assigned to the event (e.g., "Morning Assembly", "Period 3", "Dismissal").

​Audio File Target: The specific .mp3 track mapped to that slot (e.g., chime.mp3). 

​Action Button (Trash Icon): Triggers the /api/delete-bell endpoint for that specific row's index, cleanly shifting the remaining events in RAM and updating the SD profile file instantly.

​"Add New Bell" Control Form: 

​Time Pickers: Dual input dials or a dropdown selector to assign the trigger Hour and Minute.

​Label Input Field: A text entry box restricted to standard text characters to name the period.

​Audio Track Selector: A dynamic dropdown menu populated automatically by reading the file names currently resting on the SD card root directory.

​Save Event Button: Packages the inputs into a POST request to /api/add-bell, which auto-resorts the timetable chronologically so the upcoming countdown timers never skip a beat.

​3. Holiday Calendar Registry (/api/get-holidays, /api/save-holidays)

​Instead of forcing users to manually delete schedules for weekends or summer breaks, this module uses the 32-bit holiday mask engine to temporarily freeze operations.

​Month & Year Dropdowns: Allows the user to select which month's calendar layout they want to view or edit. Changing this fires a quick GET request to /api/get-holidays?month=X. 

​Interactive 31-Day Grid: A visual monthly calendar grid. Clicking a date toggles its visual state (e.g., turns the square bright blue or grey). 

​Behind the scenes: Checking a day flips the corresponding bit in a single uint32_t integer mask.

​"Commit Calendar Updates" Button: Sends the updated 32-bit mask for that specific month to /api/save-holidays. Once saved, the background vTimeEngineTask will automatically bypass all alarms on those checked dates, displaying a smooth cyan breathing animation on the physical status LED instead. 

​4. Audio Library & Uploader Center (/upload)

​This section allows users to change or add new bell chimes, emergency alerts, or national anthems over the air without pulling out the SD card.

​File Drop Zone: A drag-and-drop box or traditional file browser button restricted exclusively to handling audio files ending in .mp3 or .MP3. 

​Streaming Progress Bar: Displays the upload progress in real-time. Because the backend handles this via a high-performance chunked multipart stream, it allows users to safely upload larger high-fidelity tracks up to the designated system file ceiling without crashing the web server's memory boundaries.

​Track Inventory List: A list showing all .mp3 files found on the storage card. Next to each file is a small "Play Now" button, allowing administrators to manually test audio tracks over the school's PA speakers immediately through the web interface. 

​5. System Administration & Network Provisions (/save-wifi)

​Hidden behind authorization controls, this panel changes how the physical hardware behaves on the facility network.

​Master Audio Hardware Mute Switch: A simple toggle switch that instantly flips the physical state of PIN_MUTE_CTRL to clamp down or release the audio amplifier chip. 

​Network Provisioning Inputs: Separate text entry blocks for SSID and Password. Entering data here and clicking "Update Network" saves the credentials to the ESP32’s non-volatile EEPROM storage via Preferences and safely restarts the hardware microcontroller. 

​Forced System Reboot Button: A secondary action button that triggers a manual utility reset (ESP.restart()), useful for flushing out configurations after massive schedule overhauls. 


using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Threading.Tasks;
using ForgeTube.Config;
using ForgeTube.Data;
using Tizen.NUI;
using Tizen.NUI.BaseComponents;
using static ForgeTube.I18n;

namespace ForgeTube.Ui
{
    // Full-screen video (ESPlayer plane under a transparent UI) with SmartTube-style controls
    // (layout as in SmartTube / ytps5's player chrome):
    //  - hidden while playing; OK pauses and shows them, ◀ ▶ seek (focus on the seek bar), any other key shows them;
    //  - title, views + date, a row of actions (channel, subscribe, like count badge), a full-width seek bar
    //    with the SponsorBlock segments, and a row of round buttons:
    //    restart, -N s, play/pause, +N s, next | skip segment, subtitles, audio track, speed, quality, loop,
    //    stats (the focused one is named in a tooltip above it);
    //  - focus rows, top to bottom: actions / seek bar (◀ ▶ seek) / buttons / suggestions / description and
    //    comments (WatchSection) (Up and Down move between them); the rows below the screen slide the whole block up;
    //  - subtitles are drawn by the app (YouTube json3 tracks), above the controls while they are shown;
    //  - at the end: next in the playlist, (autoplay) the first suggestion after a short countdown, or the
    //    controls stay up on the finished video.
    public class PlayerScreen : Screen
    {
        // Player teardown joins native threads: serialise create/destroy so two players never coexist
        // (the TV has one hardware decoder; a second player would get "resource conflicted").
        private static Task lastTeardown = Task.CompletedTask;
        // Kept across videos for the session, like YouTube.
        private static double sessionSpeed = 1.0;
        private static string loopVideoId;   // loop survives the player restart that replays the video

        private enum Focus { Hidden, Actions, Timeline, Buttons, Playlist, Suggestions, Panel, Comments, UpNext }
        private enum Social { Channel, Subscribers, Subscribe, Like }

        // A pill of the actions row: icon or avatar(s), then text; sized from its text.
        private class Chip
        {
            public Social Kind;
            public View View;
            public ImageView Image;
            public ImageView SecondImage;   // collaborating channel's grouped avatar (multi-channel videos)
            public TextLabel Label;
            public bool Active;      // subscribed
            public bool Selectable = true;
            public bool Overflows;   // channel name exceeds max chip width -> marquee when chrome is visible
        }
        private enum Action { Restart, PlayPause, Next, Comments, Description, Chapters, Skip, Autoplay, Captions, Audio, Speed, Quality, Loop, Stats }

        private class Button
        {
            public Action Action;
            public View View;
            public ImageView Icon;
            public TextLabel Label;   // the skip button is a pill with text
            public View Indicator;    // lit under toggles that are on (subtitles, loop, stats); none on the skip pill
            public bool Available = true;
            public int X;
        }

        private class CaptionChoice
        {
            public CaptionTrack Track;
            public string TranslateTo = "";
        }

        private static readonly double[] Speeds = { 0.5, 0.75, 1.0, 1.25, 1.5, 1.75, 2.0 };
        private static readonly int[] DefaultHeights = { 2160, 1440, 1080, 720, 480, 360 };  // until the core answers
        private static readonly Color M3Surface = new Color(0.13f, 0.13f, 0.16f, 0.82f);
        private static readonly Color M3TitleSurface = new Color(0.08f, 0.08f, 0.10f, 0.72f);
        private static readonly Color TrackIdleColor = new Color(1, 1, 1, 0.28f);
        private static readonly Color ChapterBlue = new Color(0.22f, 0.58f, 1.0f, 1.0f);
        private static readonly Color ChapterFillBlue = new Color(0.22f, 0.58f, 1.0f, 0.48f);
        private static readonly Color ChapterTrackBlue = new Color(0.20f, 0.48f, 0.85f, 0.30f);
        private static readonly Color ChapterTickColor = new Color(0.06f, 0.06f, 0.08f, 0.95f);
        private const int ProgressWidth = 1760, ProgressX = 80;
        private const int TitleY = 808, MetaY = 846, ActionsY = 876, ChipH = 36;
        private const int TrackY = 928, ButtonsY = 970, ButtonSize = 46;
        private const int SuggestionsY = 1080 + 30;   // the suggestions row, below the screen until revealed
        private const int ChromeLift = 30 + Theme.RowHeight + 40;   // how far the block slides up to show it whole
        private const int CaptionBottomFree = 1010, CaptionBottomChrome = 780;
        private const int UpNextSeconds = 10;

        private sealed class PlayerHandle
        {
            private readonly object gate = new object();
            private IntPtr ptr;
            private int activeCalls;
            private bool closing;
            private bool destroyed;

            public PlayerHandle(IntPtr ptr)
            {
                this.ptr = ptr;
            }

            public bool IsAlive
            {
                get
                {
                    lock (gate)
                    {
                        return !closing && !destroyed && ptr != IntPtr.Zero;
                    }
                }
            }

            public void MarkClosing()
            {
                lock (gate)
                {
                    closing = true;
                }
            }

            public bool TryGetStats(out NativeCore.PlayerStats result)
            {
                IntPtr p;
                lock (gate)
                {
                    if (closing || destroyed || ptr == IntPtr.Zero)
                    {
                        result = default;
                        return false;
                    }
                    activeCalls++;
                    p = ptr;
                }
                try
                {
                    NativeCore.PlayerGetStats(p, out result);
                    return true;
                }
                finally
                {
                    lock (gate)
                    {
                        activeCalls--;
                        if (activeCalls == 0)
                        {
                            System.Threading.Monitor.PulseAll(gate);
                        }
                    }
                }
            }

            public bool TryUse(Action<IntPtr> action)
            {
                IntPtr p;
                lock (gate)
                {
                    if (closing || destroyed || ptr == IntPtr.Zero)
                    {
                        return false;
                    }
                    activeCalls++;
                    p = ptr;
                }
                try
                {
                    action(p);
                    return true;
                }
                finally
                {
                    lock (gate)
                    {
                        activeCalls--;
                        if (activeCalls == 0)
                        {
                            System.Threading.Monitor.PulseAll(gate);
                        }
                    }
                }
            }

            public T TryUse<T>(Func<IntPtr, T> func, T fallback = default)
            {
                IntPtr p;
                lock (gate)
                {
                    if (closing || destroyed || ptr == IntPtr.Zero)
                    {
                        return fallback;
                    }
                    activeCalls++;
                    p = ptr;
                }
                try
                {
                    return func(p);
                }
                finally
                {
                    lock (gate)
                    {
                        activeCalls--;
                        if (activeCalls == 0)
                        {
                            System.Threading.Monitor.PulseAll(gate);
                        }
                    }
                }
            }

            public void Destroy()
            {
                IntPtr p;
                bool needStopFirst;
                lock (gate)
                {
                    closing = true;
                    if (destroyed || ptr == IntPtr.Zero)
                    {
                        return;
                    }
                    p = ptr;
                    needStopFirst = activeCalls > 0;
                }
                // Stop decoder/sockets outside the gate if a worker (e.g. Seek) is in flight so it drains fast.
                if (needStopFirst)
                {
                    NativeCore.PlayerStop(p);
                }
                lock (gate)
                {
                    while (activeCalls > 0)
                    {
                        System.Threading.Monitor.Wait(gate);
                    }
                    if (destroyed || ptr == IntPtr.Zero)
                    {
                        return;
                    }
                    destroyed = true;
                    ptr = IntPtr.Zero;
                }
                NativeCore.PlayerDestroy(p);
            }
        }

        private readonly VideoItem item;
        private readonly View chrome;          // everything at the bottom; slides up for suggestions
        private readonly View captionLayer;    // z-order slot below chrome for lazily created captionLabel
        private readonly TextLabel stateLabel;
        private TextLabel titleLabel, metaLabel, timeLabel, durationLabel, clockLabel;
        private bool chromeBuilt;
        private Func<bool> chromePump;
        // Legacy NUI Stats for Nerds label (replaced by direct C++ Wayland subsurface HUD):
        // private TextLabel statsLabel;
        private bool statsVisible;
        private TextLabel toast, tooltip;
        private string lastTooltipText, lastTimeText, lastDurationText;
        private float lastTooltipTargetX = float.NaN;
        private float lastCaptionY = float.NaN;
        private readonly View backdrop;        // opaque while loading: the TV picture must not show through
        private ImageView poster;
        private readonly View barA, barB;      // black bars where the video does not cover the screen (4:3, 21:9)
        private readonly View spinner;
        private Animation spin;
        private View track, progressFill, playhead, chipsHost;
        private View chapterHighlight, chapterInfoPill;
        private TextLabel chapterInfoLabel;
        private readonly List<View> markViews = new List<View>();
        private readonly List<View> chapterTickViews = new List<View>();
        private readonly List<Button> buttons = new List<Button>();
        private readonly List<Button> rightButtons = new List<Button>();  // laid out from the right edge
        private readonly List<int> visibleOrder = new List<int>();        // button indices sorted by X
        private Button playButton, chaptersButton;
        private Button skipButton;
        private ListPanel panel;
        private TextLabel captionLabel;
        private readonly List<Chip> chips = new List<Chip>();
        private int chipIndex;
        private VideoDetails details;
        private bool signedIn;
        private bool socialBusy;
        private FeedRow playlistRow, suggestions;
        private CommentsPanel commentsPanel;
        private bool hdrUiMode;
        private Focus focus = Focus.Hidden;
        private Focus panelReturnFocus = Focus.Buttons;
        private List<ChannelBadge> pickerChannels;
        private int buttonIndex;
        private Action panelKind;
        private Animation slide, chromeFade, chipScaleAnim, btnScaleAnim, actionHudAnim, tooltipAnim;

        // Lightweight action HUD (play/pause, -10s/+10s, long-press seek) + storyboard preview.
        private View actionHud;
        private TextLabel actionHudLabel;
        private View hudTrack, hudFill;
        private DateTime actionHudUntil;
        private bool actionHudShown;
        private bool hudTrackShown;
        private int lastHudFillW = -1;
        private const int HudTrackW = 1320, HudTrackX = (1920 - HudTrackW) / 2, HudTrackY = 1016, HudTrackH = 5;
        private View sbBox;
        private ImageView sbImage;
        private TextLabel sbTime;
        private float sbCellW = 1f, sbCellH = 1f;
        private ImageView[] sbPrefetch;
        private readonly int[] sbPrefetchSheet = { -1, -1 };
        private StoryboardSpec storyboard;
        private int sbLoadedSheet = -1, sbLastCol = -1, sbLastRow = -1;
        private string sbLastTime;
        private bool sbShown;
        private DateTime sbIdleAt;
        private Timer holdSeekTimer, tapSeekTimer;
        private const int TapSeekCommitMs = 400;
        private int heldSeekDir;
        private long seekOriginMs = -1;
        private bool longPressSeeking;

        private sealed class StoryboardSpec
        {
            public string BaseUrl;
            public int Level, FrameW, FrameH, FrameCount, Cols, Rows, IntervalMs;
            public string Name, Sigh;

            public static StoryboardSpec Parse(string spec)
            {
                if (string.IsNullOrEmpty(spec))
                {
                    return null;
                }
                string[] parts = spec.Split('|');
                if (parts.Length < 2)
                {
                    return null;
                }
                string baseUrl = parts[0];
                StoryboardSpec best = null;
                for (int i = 1; i < parts.Length; i++)
                {
                    string[] f = parts[i].Split('#');
                    if (f.Length < 8)
                    {
                        continue;
                    }
                    if (!int.TryParse(f[0], out int fw) || !int.TryParse(f[1], out int fh) ||
                        !int.TryParse(f[2], out int count) || !int.TryParse(f[3], out int cols) ||
                        !int.TryParse(f[4], out int rows) || !int.TryParse(f[5], out int interval) ||
                        fw <= 0 || fh <= 0 || cols <= 0 || rows <= 0 || count <= 0)
                    {
                        continue;
                    }
                    var cand = new StoryboardSpec
                    {
                        BaseUrl = baseUrl,
                        Level = i - 1,
                        FrameW = fw,
                        FrameH = fh,
                        FrameCount = count,
                        Cols = cols,
                        Rows = rows,
                        IntervalMs = interval,
                        Name = f[6],
                        Sigh = f[7],
                    };
                    if (best == null || (fw <= 320 && fw >= best.FrameW))
                    {
                        best = cand;
                    }
                }
                return best;
            }

            public int SheetCount => Math.Max(1, (FrameCount + (Cols * Rows) - 1) / (Cols * Rows));

            public int RowsForSheet(int sheet)
            {
                int perSheet = Cols * Rows;
                int remaining = FrameCount - sheet * perSheet;
                return Math.Max(1, Math.Min(Rows, (remaining + Cols - 1) / Cols));
            }

            public (int sheet, int col, int row, int sheetRows) Resolve(long posMs, long durationMs)
            {
                int frame;
                if (IntervalMs > 0)
                {
                    frame = (int)(posMs / IntervalMs);
                }
                else if (durationMs > 0)
                {
                    frame = (int)(posMs * FrameCount / durationMs);
                }
                else
                {
                    frame = 0;
                }
                frame = Math.Max(0, Math.Min(FrameCount - 1, frame));
                int perSheet = Cols * Rows;
                int sheet = frame / perSheet;
                int inSheet = frame % perSheet;
                int row = inSheet / Cols;
                int col = inSheet % Cols;
                return (sheet, col, row, RowsForSheet(sheet));
            }

            public string SheetUrl(int sheet)
            {
                string name = Name.Replace("$M", sheet.ToString());
                string url = BaseUrl.Replace("$L", Level.ToString()).Replace("$N", name);
                if (!string.IsNullOrEmpty(Sigh))
                {
                    url += (url.IndexOf('?') >= 0 ? "&sigh=" : "?sigh=") + Sigh;
                }
                return url;
            }
        }

        // End of video: "up next" card
        private View upNext;
        private TextLabel upNextCountdown;
        private Widgets.PillButton upNextPlay, upNextCancel;
        private int upNextFocus;
        private DateTime upNextAt;
        private VideoItem upNextItem;

        private PlayerHandle playerHandle;
        private bool closing;
        private int closingFlag;
        private int startGen;
        private bool initialized;
        private bool fatalError;
        private bool ended;
        private Timer tick, captionTick;
        private DateTime chromeUntil;
        private DateTime toastUntil;
        private long pendingSeekMs = -1;   // accumulated target while the user holds Left/Right
        private DateTime pendingSeekAt;
        private long seekingTargetMs = -1;
        private DateTime seekingUntil;
        private int seekingInFlight;
        private readonly object seekLock = new();
        private long queuedSeekMs = -1;
        private bool seekWorkerActive;
        private DateTime seekStartAt;
        private int seekDirection;
        private DateTime lastSysSampleAt;
        private DateTime lastStatsUiAt;
        private int sysSampleInFlight;
        private TimeSpan lastProcCpu;
        private long lastSysTotalCpu, lastSysIdleCpu;
        private long[] lastCoreTotalCpu = Array.Empty<long>();
        private long[] lastCoreIdleCpu = Array.Empty<long>();
        private string sysStatsLine = "";
        private string runtimeStatsTag;
        private string tlsStatsTag;
        private NativeCore.PlayerStats stats;
        private List<SkipSegment> segments = new List<SkipSegment>();
        private List<VideoChapter> chapters = new List<VideoChapter>();
        private bool chaptersFromDetails;
        private bool chapterMarksDrawn;
        private bool chapterSeekMode;
        private int chapterSeekIndex;
        private string lastChapterInfoText;
        private SkipSegment offered;       // manual segment currently offered with the skip button
        private bool marksDrawn;
        private bool playbackStarted;      // the OSD timeout counts from the first frame, not from the loading screen
        private DateTime noSkipUntil;      // let a just-issued seek settle before checking segments
        private long resumeMs;             // position to start at
        private int maxHeight;
        private string audioTrack;         // requested audio track id / language ("" = original)
        private PlaybackInfo info = new PlaybackInfo();
        private bool live;                 // broadcast: no timeline, no seeking
        private bool InList => !string.IsNullOrEmpty(item.PlaylistId);
        private bool Loop => loopVideoId == item.Id;
        private bool autoplay;
        private View autoplayKnob;
        private DateTime lastSave;
        private DateTime lastBtCheck;
        private DateTime audioRouteFollowUpAt;
        private int seenAudioRouteSeq;
        private int btCheckInFlight;
        private int appliedAudioDelayMs = -1;
        private string activeAudioRoute = "";
        private string lastPlayIcon;
        private int lastClockHour = -1, lastClockMin = -1;
        private string preloadedVideoId;

        private CaptionChoice captions;    // null: off
        private List<CaptionCue> cues;
        private int cueCursor;
        private long lastCuePosMs = -1;
        private int captionGeneration;
        private string captionShown = "";
        private CaptionCue shownCue0, shownCue1;
        private bool captionsAutoPicked;

        private readonly long createdTicks;

        public PlayerScreen(App app, VideoItem item, long startMs = -1, int maxHeight = 0) : base(app)
        {
            createdTicks = Util.Prof.Now();
            using var _prof = Util.Prof.Scope("ui.PlayerScreen.ctor");
            this.item = item;
            this.maxHeight = maxHeight > 0 ? maxHeight : app.Config.Player.MaxHeight;
            audioTrack = app.Config.Player.AudioLang;
            autoplay = app.Config.Player.Autoplay;
            if (loopVideoId != item.Id)
            {
                loopVideoId = null;
            }
            Root.BackgroundColor = Color.Transparent;
            if (startMs >= 0)
            {
                resumeMs = startMs;
            }
            else
            {
                resumeMs = ResumePoint(item);
            }

            // Loading backdrop: black + the video's thumbnail, dimmed. Hidden once frames are on screen
            // (the video plane is under this transparent UI).
            backdrop = new View { Size = new Size(1920, 1080), BackgroundColor = Color.Black };
            poster = new ImageView
            {
                Size = new Size(1920, 1080),
                Opacity = 0.35f,
            };
            Widgets.RoundedImage(poster, "https://i.ytimg.com/vi/" + item.Id + "/hq720.jpg", 0, 640, 360);
            backdrop.Add(poster);
            Root.Add(backdrop);
            barA = new View { BackgroundColor = Color.Black };
            barB = new View { BackgroundColor = Color.Black };
            barA.Hide();
            barB.Hide();
            Root.Add(barA);
            Root.Add(barB);

            spinner = Widgets.Spinner(96, Theme.Text, out spin);
            spinner.Position = new Position(960, 470);
            Root.Add(spinner);
            stateLabel = Widgets.Label(T("Loading…"), Theme.BodySize + 2, Theme.Text, 1920, 80);
            stateLabel.HorizontalAlignment = HorizontalAlignment.Center;
            stateLabel.Position = new Position(0, 540);
            Root.Add(stateLabel);

            // Subtitles: under the controls in z-order; created lazily when the first cue is displayed.
            captionLayer = new View { Size = new Size(1920, 1080) };
            Root.Add(captionLayer);

            int extraRowsHeight = InList ? Theme.RowHeight : 0;
            chrome = new View { Size = new Size(1920, 1080 + ChromeLift + extraRowsHeight) };
            chrome.Hide();
            Root.Add(chrome);
            signedIn = YouTube.SignedIn();

            if (app.Config.Player.ShowStats)
            {
                statsVisible = true;
                // Legacy NUI Stats for Nerds:
                // EnsureStatsLabel();
                // statsLabel.Show();
            }
        }

        // Builds the OSD chrome lazily on the first UiWork tick (while PlayerCreateYouTube runs on a
        // background thread) or on demand if a key arrives first, keeping PlayerScreen.ctor under ~5 ms.
        private void EnsureChrome()
        {
            if (chromeBuilt)
            {
                return;
            }
            chromeBuilt = true;
            using var _prof = Util.Prof.Scope("ui.PlayerScreen.BuildChrome");
            int extraRowsHeight = InList ? Theme.RowHeight : 0;
            // Light gradients (top for the clock, bottom for the controls) instead of opaque bands; below the
            // screen, under the suggestions row, the bottom one's darkest shade continues.
            chrome.Add(new ImageView { ResourceUrl = Theme.Image("scrim_top"), Size = new Size(1920, 120) });
            chrome.Add(new ImageView { ResourceUrl = Theme.Image("scrim_bottom"), Size = new Size(1920, 300), Position = new Position(0, 780) });
            var under = Widgets.Box(new Color(0, 0, 0, 0.8f), 1920, ChromeLift + extraRowsHeight);
            under.PositionY = 1080;
            chrome.Add(under);

            titleLabel = Widgets.Label("", Theme.BodySize + 2, Theme.Text, ProgressWidth, 34);
            titleLabel.BackgroundColor = M3TitleSurface;
            Widgets.Round(titleLabel, 10);
            titleLabel.Position = new Position(ProgressX, TitleY);
            SetTitle(item.Title);
            chrome.Add(titleLabel);
            metaLabel = Widgets.Label("", Theme.SmallSize - 2, new Color(0.90f, 0.90f, 0.92f, 1f), ProgressWidth, 26);
            metaLabel.BackgroundColor = M3TitleSurface;
            Widgets.Round(metaLabel, 13);
            metaLabel.VerticalAlignment = VerticalAlignment.Center;
            metaLabel.Position = new Position(ProgressX, MetaY);
            SetMeta(MetaLine());
            chrome.Add(metaLabel);
            chipsHost = new View { Size = new Size(1920, 1080) };
            chrome.Add(chipsHost);
            AddChip(Social.Channel, null, string.IsNullOrEmpty(item.Channel) ? T("Channel") : item.Channel);
            LayoutChips();
            clockLabel = Widgets.Label("", Theme.SmallSize + 2, Theme.Text, 104, 38);
            clockLabel.BackgroundColor = M3Surface;
            Widgets.Round(clockLabel, 19);
            clockLabel.Position = new Position(1776, 28);
            clockLabel.HorizontalAlignment = HorizontalAlignment.Center;
            clockLabel.VerticalAlignment = VerticalAlignment.Center;
            chrome.Add(clockLabel);

            track = Widgets.Rounded(TrackIdleColor, ProgressWidth, 5, 2.5f);
            track.Position = new Position(ProgressX, TrackY);
            chrome.Add(track);
            progressFill = Widgets.Rounded(Theme.Accent, 0, 5, 2.5f);
            track.Add(progressFill);
            playhead = Widgets.Rounded(Theme.Accent, 10, 24, 5);
            playhead.Position = new Position(ProgressX - 5, TrackY - 7);
            playhead.Hide();
            chrome.Add(playhead);
            timeLabel = Widgets.Label("", Theme.SmallSize - 1, Theme.Text, 400);
            timeLabel.Position = new Position(ProgressX, TrackY + 10);
            chrome.Add(timeLabel);
            durationLabel = Widgets.Label("", Theme.SmallSize - 1, Theme.Text, 300);
            durationLabel.Position = new Position(ProgressX + ProgressWidth - 300, TrackY + 10);
            durationLabel.HorizontalAlignment = HorizontalAlignment.End;
            chrome.Add(durationLabel);

            int x = ProgressX;
            AddButton(Action.Restart, "restart", ref x);
            playButton = AddButton(Action.PlayPause, "pause", ref x);
            AddButton(Action.Next, "skip_next", ref x);
            AddButton(Action.Comments, null, ref x);
            AddButton(Action.Description, "info_outline", ref x);
            chaptersButton = AddButton(Action.Chapters, null, ref x);
            chaptersButton.Available = false;
            // Right group, right to left.
            AddRightButton(Action.Stats, "stats");
            AddRightButton(Action.Loop, "repeat");
            AddRightButton(Action.Quality, "quality");
            AddRightButton(Action.Audio, "audio_track").Available = false;      // until the video has several
            AddRightButton(Action.Speed, "speed");
            AddRightButton(Action.Captions, "subtitles").Available = false;     // until the video has some
            AddRightButton(Action.Autoplay, null);
            LayoutRightButtons();
        }

        private void EnsureCaptionLabel()
        {
            if (captionLabel != null)
            {
                return;
            }
            captionLabel = Widgets.Label("", 40, Color.White);
            captionLabel.MultiLine = true;
            captionLabel.HorizontalAlignment = HorizontalAlignment.Center;
            captionLabel.ParentOrigin = Tizen.NUI.ParentOrigin.TopLeft;
            captionLabel.PivotPoint = Tizen.NUI.PivotPoint.BottomCenter;
            captionLabel.PositionUsesPivotPoint = true;
            captionLabel.Position = new Position(960, CaptionBottomFree);
            ApplyCaptionStyle();
            captionLabel.TextColor = hdrUiMode ? new Color(0.62f, 0.62f, 0.62f, 0.92f) : Color.White;
            captionLabel.Hide();
            captionLayer.Add(captionLabel);
        }

        /* Legacy NUI Stats for Nerds (replaced by direct C++ Wayland subsurface HUD):
        private void EnsureStatsLabel()
        {
            if (statsLabel != null)
            {
                return;
            }
            statsLabel = Widgets.Label("", Theme.SmallSize - 3, Theme.Text, 980, 0);
            statsLabel.MultiLine = true;
            statsLabel.Ellipsis = false;
            statsLabel.WidthResizePolicy = ResizePolicyType.Fixed;
            statsLabel.SizeWidth = 980;
            statsLabel.HeightResizePolicy = ResizePolicyType.UseNaturalSize;
            statsLabel.BackgroundColor = M3TitleSurface;
            Widgets.Round(statsLabel, 14);
            statsLabel.Position = new Position(36, 28);
            statsLabel.Opacity = hdrUiMode ? 0.75f : 1.0f;
            statsLabel.Hide();
            Root.Add(statsLabel);
        }
        */

        private void EnsureToast()
        {
            if (toast != null)
            {
                return;
            }
            toast = Widgets.Label("", Theme.BodySize - 2, Theme.Text, 0, 0);
            toast.BackgroundColor = new Color(0.13f, 0.13f, 0.16f, 0.92f);
            Widgets.Round(toast, 20);
            toast.ParentOrigin = Tizen.NUI.ParentOrigin.TopLeft;
            toast.PivotPoint = Tizen.NUI.PivotPoint.TopCenter;
            toast.PositionUsesPivotPoint = true;
            toast.Position = new Position(960, 32);
            toast.Opacity = hdrUiMode ? 0.80f : 1.0f;
            toast.Hide();
            Root.Add(toast);
        }

        private void EnsureActionHud()
        {
            if (actionHud != null)
            {
                return;
            }
            actionHud = Widgets.Rounded(new Color(0.08f, 0.08f, 0.10f, 0.86f), 260, 56, 28);
            actionHud.ParentOrigin = Tizen.NUI.ParentOrigin.TopLeft;
            actionHud.PivotPoint = Tizen.NUI.PivotPoint.BottomCenter;
            actionHud.PositionUsesPivotPoint = true;
            actionHud.Position = new Position(960, 996);
            actionHud.Opacity = 0f;
            actionHud.Hide();
            actionHudLabel = Widgets.Bold(Widgets.Label("", Theme.BodySize + 2, Theme.Text));
            actionHudLabel.ParentOrigin = Tizen.NUI.ParentOrigin.Center;
            actionHudLabel.PivotPoint = Tizen.NUI.PivotPoint.Center;
            actionHudLabel.PositionUsesPivotPoint = true;
            actionHud.Add(actionHudLabel);
            Root.Add(actionHud);

            hudTrack = Widgets.Rounded(new Color(1f, 1f, 1f, 0.25f), HudTrackW, HudTrackH, HudTrackH / 2f);
            hudTrack.Position = new Position(HudTrackX, HudTrackY);
            hudTrack.Opacity = 0f;
            hudTrack.Hide();
            hudFill = Widgets.Rounded(Theme.Accent, 0, HudTrackH, HudTrackH / 2f);
            hudTrack.Add(hudFill);
            Root.Add(hudTrack);
        }

        private void ShowActionHud(string text, int durationMs = 1100, long? progressMs = null)
        {
            EnsureActionHud();
            actionHudLabel.Text = "   " + text + "   ";
            float w = Math.Max(180f, Math.Min(680f, text.Length * (Theme.BodySize + 2) * 0.62f + 64f));
            actionHud.SizeWidth = w;
            actionHudUntil = DateTime.Now.AddMilliseconds(durationMs);

            bool showBar = !live && stats.DurationMs > 0;
            if (showBar)
            {
                long pos = progressMs ?? (pendingSeekMs >= 0 ? pendingSeekMs : seekingTargetMs >= 0 ? seekingTargetMs : stats.PositionMs);
                double frac = Math.Max(0, Math.Min(1, (double)pos / stats.DurationMs));
                int fillW = (int)Math.Round(HudTrackW * frac);
                if (fillW != lastHudFillW)
                {
                    lastHudFillW = fillW;
                    hudFill.SizeWidth = fillW;
                }
            }

            if (!actionHudShown || showBar != hudTrackShown)
            {
                float targetOpacity = hdrUiMode ? 0.82f : 1.0f;
                float barOpacity = hdrUiMode ? 0.78f : 0.90f;
                if (actionHudAnim == null)
                {
                    actionHudAnim = new Animation(140);
                }
                else
                {
                    actionHudAnim.Stop();
                    actionHudAnim.Clear();
                }
                if (!actionHudShown)
                {
                    actionHudShown = true;
                    actionHud.Show();
                    actionHud.RaiseToTop();
                    actionHudAnim.AnimateTo(actionHud, "Opacity", targetOpacity, Widgets.EaseOut);
                }
                if (showBar && !hudTrackShown)
                {
                    hudTrackShown = true;
                    hudTrack.Show();
                    hudTrack.RaiseToTop();
                    actionHudAnim.AnimateTo(hudTrack, "Opacity", barOpacity, Widgets.EaseOut);
                }
                else if (!showBar && hudTrackShown)
                {
                    hudTrackShown = false;
                    hudTrack.Opacity = 0f;
                    hudTrack.Hide();
                }
                actionHudAnim.Play();
                UpdateIdleTickRate();
            }
        }

        private void HideActionHud()
        {
            if (!actionHudShown && !hudTrackShown)
            {
                return;
            }
            actionHudShown = false;
            hudTrackShown = false;
            actionHudAnim?.Stop();
            if (actionHud != null)
            {
                actionHud.Opacity = 0f;
                actionHud.Hide();
            }
            if (hudTrack != null)
            {
                hudTrack.Opacity = 0f;
                hudTrack.Hide();
            }
        }

        private const int SbW = 256, SbH = 144;

        private void EnsureStoryboardUi()
        {
            if (sbBox != null)
            {
                return;
            }
            sbBox = Widgets.Rounded(new Color(0.06f, 0.06f, 0.08f, 0.94f), SbW + 8, SbH + 40, 14);
            sbBox.BorderlineWidth = 1.5f;
            sbBox.BorderlineColor = new Color(1f, 1f, 1f, 0.18f);
            sbBox.Hide();
            // Single GPU-rounded ImageView cropped via RelativeVector4 PixelArea (zero ClipToBoundingBox
            // pass and no oversized sprite-sheet view).
            sbImage = new ImageView
            {
                Position = new Position(4, 4),
                Size = new Size(SbW, SbH),
                BackgroundColor = Color.Black,
            };
            Widgets.Round(sbImage, 10);
            sbBox.Add(sbImage);
            sbTime = Widgets.Bold(Widgets.Label("", Theme.SmallSize, Theme.Text, SbW, 28));
            sbTime.HorizontalAlignment = HorizontalAlignment.Center;
            sbTime.VerticalAlignment = VerticalAlignment.Center;
            sbTime.Position = new Position(4, SbH + 8);
            sbBox.Add(sbTime);
            Root.Add(sbBox);
            // Tiny invisible cache-warming ImageViews to prefetch adjacent storyboard sheets (sheet +/- 1)
            // without visible overdraw. Cleared on new video load and 10 s idle timeout.
            sbPrefetch = new ImageView[2];
            for (int i = 0; i < sbPrefetch.Length; i++)
            {
                var iv = new ImageView { Size = new Size(1, 1), Position = new Position(-10, -10), Opacity = 0f };
                Root.Add(iv);
                sbPrefetch[i] = iv;
            }
        }

        private void PrefetchStoryboardSheets(int currentSheet)
        {
            if (storyboard == null || sbPrefetch == null)
            {
                return;
            }
            int sheetCount = storyboard.SheetCount;
            int prev = currentSheet - 1 >= 0 ? currentSheet - 1 : -1;
            int next = currentSheet + 1 < sheetCount ? currentSheet + 1 : -1;
            int[] targets = { prev, next };
            bool[] slotKeep = new bool[2];
            bool[] targetDone = new bool[2];
            for (int t = 0; t < targets.Length; t++)
            {
                if (targets[t] < 0)
                {
                    targetDone[t] = true;
                    continue;
                }
                for (int s = 0; s < sbPrefetchSheet.Length; s++)
                {
                    if (sbPrefetchSheet[s] == targets[t])
                    {
                        slotKeep[s] = true;
                        targetDone[t] = true;
                        break;
                    }
                }
            }
            for (int t = 0; t < targets.Length; t++)
            {
                if (targetDone[t])
                {
                    continue;
                }
                int target = targets[t];
                for (int s = 0; s < sbPrefetchSheet.Length; s++)
                {
                    if (!slotKeep[s])
                    {
                        slotKeep[s] = true;
                        sbPrefetchSheet[s] = target;
                        int rows = storyboard.RowsForSheet(target);
                        UiShaders.LoadSpriteSheet(sbPrefetch[s], storyboard.SheetUrl(target), SbW * storyboard.Cols, SbH * rows);
                        break;
                    }
                }
            }
            for (int s = 0; s < sbPrefetchSheet.Length; s++)
            {
                if (!slotKeep[s] && sbPrefetchSheet[s] != -1)
                {
                    sbPrefetchSheet[s] = -1;
                    sbPrefetch[s].ResourceUrl = "";
                }
            }
        }

        private void ClearStoryboardCache()
        {
            sbLoadedSheet = -1;
            sbLastCol = -1;
            sbLastRow = -1;
            if (sbImage != null)
            {
                sbImage.ResourceUrl = "";
            }
            if (sbPrefetch != null)
            {
                for (int i = 0; i < sbPrefetch.Length; i++)
                {
                    sbPrefetchSheet[i] = -1;
                    if (sbPrefetch[i] != null)
                    {
                        sbPrefetch[i].ResourceUrl = "";
                    }
                }
            }
        }

        private void UpdateStoryboardPreview(long targetMs)
        {
            if (storyboard == null || live || stats.DurationMs <= 0)
            {
                HideStoryboardPreview();
                return;
            }
            EnsureStoryboardUi();
            var (sheet, col, row, sheetRows) = storyboard.Resolve(targetMs, stats.DurationMs);
            if (sheet != sbLoadedSheet)
            {
                sbLoadedSheet = sheet;
                sbLastCol = -1;
                sbLastRow = -1;
                // Keep the sheet unscaled so PixelArea UV crops align pixel-for-pixel.
                UiShaders.LoadSpriteSheet(sbImage, storyboard.SheetUrl(sheet), SbW * storyboard.Cols, SbH * sheetRows);
                sbCellW = 1f / storyboard.Cols;
                sbCellH = 1f / sheetRows;
                PrefetchStoryboardSheets(sheet);
            }
            if (col != sbLastCol || row != sbLastRow)
            {
                sbLastCol = col;
                sbLastRow = row;
                sbImage.PixelArea = new RelativeVector4((float)col / storyboard.Cols, (float)row / sheetRows, sbCellW, sbCellH);
            }
            string timeText = Format(targetMs);
            if (sbLastTime != timeText)
            {
                sbLastTime = timeText;
                sbTime.Text = timeText;
            }
            float x;
            float y;
            if (chrome.Visibility)
            {
                double frac = Math.Max(0, Math.Min(1, (double)targetMs / stats.DurationMs));
                float px = ProgressX + (float)(ProgressWidth * frac);
                x = Math.Max(ProgressX, Math.Min(ProgressX + ProgressWidth - (SbW + 8), px - (SbW + 8) / 2f));
                y = TrackY - (SbH + 40) - (chapterSeekMode ? 64 : 24);
            }
            else
            {
                double frac = Math.Max(0, Math.Min(1, (double)targetMs / stats.DurationMs));
                float px = HudTrackX + (float)(HudTrackW * frac);
                x = Math.Max(HudTrackX, Math.Min(HudTrackX + HudTrackW - (SbW + 8), px - (SbW + 8) / 2f));
                y = 996 - 56 - (SbH + 40) - 18;
            }
            sbBox.PositionX = x;
            sbBox.PositionY = y;
            if (!sbShown)
            {
                sbShown = true;
                sbBox.Opacity = hdrUiMode ? 0.85f : 1.0f;
                sbBox.Show();
                sbBox.RaiseToTop();
            }
        }

        private void HideStoryboardPreview()
        {
            if (sbShown)
            {
                sbShown = false;
                sbIdleAt = DateTime.Now;
                sbBox?.Hide();
            }
        }

        private void EnsureTooltip()
        {
            if (tooltip != null)
            {
                return;
            }
            tooltip = Widgets.Label("", Theme.SmallSize - 1, Theme.CardTextFocused);
            tooltip.BackgroundColor = hdrUiMode ? new Color(0.12f, 0.12f, 0.12f, 0.88f) : Theme.CardInfoFocused;
            tooltip.TextColor = hdrUiMode ? new Color(0.75f, 0.75f, 0.75f, 1.0f) : Theme.CardTextFocused;
            Widgets.Round(tooltip, 10);
            tooltip.ParentOrigin = Tizen.NUI.ParentOrigin.TopLeft;
            tooltip.PivotPoint = Tizen.NUI.PivotPoint.TopCenter;
            tooltip.PositionUsesPivotPoint = true;
            tooltip.Hide();
            chrome.Add(tooltip);
        }

        private void EnsureChapterSeekUi()
        {
            if (chapterHighlight != null)
            {
                return;
            }
            chapterHighlight = Widgets.Rounded(ChapterBlue, 0, 4, 2);
            chapterHighlight.Hide();
            track.Add(chapterHighlight);
            chapterInfoPill = Widgets.Rounded(new Color(0.08f, 0.10f, 0.15f, 0.94f), 220, 36, 18);
            chapterInfoPill.BorderlineWidth = 1.5f;
            chapterInfoPill.BorderlineColor = ChapterBlue;
            chapterInfoPill.Position = new Position(ProgressX, TrackY - 48);
            chapterInfoPill.Hide();
            chrome.Add(chapterInfoPill);
            chapterInfoLabel = Widgets.Bold(Widgets.Label("", Theme.SmallSize - 1, Theme.Text, 192, 36));
            chapterInfoLabel.HorizontalAlignment = HorizontalAlignment.Center;
            chapterInfoLabel.VerticalAlignment = VerticalAlignment.Center;
            chapterInfoLabel.Ellipsis = true;
            chapterInfoLabel.Position = new Position(14, 0);
            chapterInfoPill.Add(chapterInfoLabel);
        }

        private void EnsureSkipButton()
        {
            if (skipButton == null)
            {
                skipButton = AddSkipButton();
            }
        }

        private void EnsurePanel()
        {
            if (panel != null)
            {
                return;
            }
            panel = new ListPanel { Opacity = hdrUiMode ? 0.82f : 1.0f };
            Root.Add(panel);
        }

        private void EnsureCommentsPanel()
        {
            if (commentsPanel != null)
            {
                return;
            }
            commentsPanel = new CommentsPanel(item.Id, Root);
            commentsPanel.Toast = text => Toast(text);
            Root.Add(commentsPanel);
        }

        private Button AddButton(Action action, string icon, ref int x)
        {
            var b = MakeButton(action, icon, x);
            x += 58;
            return b;
        }

        private Button AddRightButton(Action action, string icon)
        {
            Button b = MakeButton(action, icon, 0);
            rightButtons.Add(b);
            return b;
        }

        private Button MakeButton(Action action, string icon, int x)
        {
            var view = new View { Position = new Position(x, ButtonsY), Size = new Size(ButtonSize, ButtonSize),
                                  BackgroundColor = M3Surface, PivotPoint = Tizen.NUI.PivotPoint.Center,
                                  PositionUsesPivotPoint = false };
            Widgets.Round(view, ButtonSize / 2);
            ImageView img = null;
            if (action == Action.Comments)
            {
                // Native Tizen.NUI chat bubble icon.
                var bubble = Widgets.Rounded(Theme.Text, 22, 16, 4);
                bubble.Position = new Position(12, 13);
                var line1 = Widgets.Rounded(M3Surface, 14, 2, 1);
                line1.Position = new Position(4, 5);
                bubble.Add(line1);
                var line2 = Widgets.Rounded(M3Surface, 9, 2, 1);
                line2.Position = new Position(4, 10);
                bubble.Add(line2);
                view.Add(bubble);
                var tail = Widgets.Rounded(Theme.Text, 5, 5, 1);
                tail.Position = new Position(14, 27);
                view.Add(tail);
            }
            else if (action == Action.Chapters)
            {
                // Native Tizen.NUI timestamp/clock icon.
                var dial = Widgets.Rounded(Color.Transparent, 22, 22, 11);
                dial.Position = new Position(12, 12);
                dial.BorderlineWidth = 2f;
                dial.BorderlineColor = Theme.Text;
                var handV = Widgets.Rounded(Theme.Text, 2, 7, 1);
                handV.Position = new Position(10, 5);
                dial.Add(handV);
                var handH = Widgets.Rounded(Theme.Text, 6, 2, 1);
                handH.Position = new Position(10, 10);
                dial.Add(handH);
                view.Add(dial);
            }
            else if (action == Action.Autoplay)
            {
                // Native Tizen.NUI toggle switch icon.
                var trackPill = Widgets.Rounded(Color.Transparent, 28, 16, 8);
                trackPill.Position = new Position(9, 15);
                trackPill.BorderlineWidth = 2f;
                trackPill.BorderlineColor = Theme.Text;
                autoplayKnob = Widgets.Rounded(Theme.Text, 10, 10, 5);
                autoplayKnob.Position = new Position(autoplay ? 14 : 4, 3);
                trackPill.Add(autoplayKnob);
                view.Add(trackPill);
            }
            else
            {
                img = new ImageView { ResourceUrl = Theme.Icon(icon), Size = new Size(26, 26), Position = new Position(10, 10) };
                view.Add(img);
            }
            chrome.Add(view);
            var indicator = Widgets.Rounded(Theme.Accent, 16, 3, 1.5f);
            indicator.Position = new Position(x + (ButtonSize - 16) / 2, ButtonsY + ButtonSize + 5);
            indicator.Hide();
            chrome.Add(indicator);
            var b = new Button { Action = action, View = view, Icon = img, Indicator = indicator, X = x };
            buttons.Add(b);
            return b;
        }

        // "Skip <segment>" pill, only present while a manual SponsorBlock segment is offered.
        private Button AddSkipButton()
        {
            var view = new View { Position = new Position(0, ButtonsY), Size = new Size(220, ButtonSize),
                                  BackgroundColor = M3Surface, PivotPoint = Tizen.NUI.PivotPoint.Center,
                                  PositionUsesPivotPoint = false };
            Widgets.Round(view, ButtonSize / 2);
            var img = new ImageView { ResourceUrl = Theme.Icon("skip_segment"), Size = new Size(24, 24), Position = new Position(14, 11) };
            view.Add(img);
            var label = Widgets.Label(T("Skip"), Theme.SmallSize - 1, Theme.Text, 162, ButtonSize);
            label.VerticalAlignment = VerticalAlignment.Center;
            label.Position = new Position(46, 0);
            view.Add(label);
            chrome.Add(view);
            var b = new Button { Action = Action.Skip, View = view, Icon = img, Label = label, Available = false };
            buttons.Add(b);
            rightButtons.Add(b);
            return b;
        }

        // Right group packed against the right edge; unavailable buttons leave no gap.
        private void LayoutRightButtons()
        {
            int right = ProgressX + ProgressWidth;
            foreach (Button b in rightButtons)
            {
                Widgets.SetVisible(b.View, b.Available);
                if (!b.Available)
                {
                    b.Indicator?.Hide();
                    continue;
                }
                right -= (int)b.View.SizeWidth;
                b.X = right;
                b.View.PositionX = right;
                if (b.Indicator != null)
                {
                    b.Indicator.PositionX = right + (b.View.SizeWidth - 16) / 2;
                }
                right -= 10;
            }
            if (chaptersButton != null)
            {
                Widgets.SetVisible(chaptersButton.View, chaptersButton.Available);
                if (!chaptersButton.Available)
                {
                    chaptersButton.Indicator?.Hide();
                }
            }
            visibleOrder.Clear();
            for (int i = 0; i < buttons.Count; i++)
            {
                if (buttons[i].Available)
                {
                    visibleOrder.Add(i);
                }
            }
            visibleOrder.Sort((a, b) => buttons[a].X.CompareTo(buttons[b].X));
            if (focus == Focus.Buttons && (buttonIndex < 0 || buttonIndex >= buttons.Count || !buttons[buttonIndex].Available))
            {
                buttonIndex = buttons.IndexOf(playButton);
            }
            UpdateIndicators();
        }

        // ---------------------------------------------------------------- lifecycle

        public override void OnShow()
        {
            closing = false;
            ResetScope();
            System.Threading.Volatile.Write(ref closingFlag, 0);
            ended = false;
            fatalError = false;
            Window.Default.BackgroundColor = Color.Transparent;
            if (chromeBuilt)
            {
                ShowChrome(Focus.Hidden);
            }
            else
            {
                chromePump ??= () =>
                {
                    if (!closing)
                    {
                        EnsureChrome();
                        if (!fatalError)
                        {
                            ShowChrome(Focus.Hidden);
                        }
                    }
                    return false;
                };
                UiWork.Request(chromePump);
            }
            SetTickInterval(80);
            if (captionTick != null)
            {
                captionTick.Stop();
                captionTick.Dispose();
            }
            captionTick = new Timer(100);
            captionTick.Tick += (s, e) => UiGuard.Tick("PlayerScreen.UpdateCaption", () => { UpdateCaption(); return !closing; });
            if (cues != null && cues.Count > 0)
            {
                captionTick.Start();
            }
            UiGuard.Fire("PlayerScreen.Start", Start);
        }

        private async Task Start()
        {
            int gen = System.Threading.Interlocked.Increment(ref startGen);
            IntPtr window = App.EcoreWindow;
            int w = (int)Window.Default.WindowSize.Width, h = (int)Window.Default.WindowSize.Height;
            if (App.Config.SponsorBlockEnabled && segments.Count == 0)
            {
                UiGuard.Fire("PlayerScreen.LoadSegments", LoadSegments);
            }
            long start = resumeMs;
            resumeMs = 0;
            if (start > 0)
            {
                Toast(T("Resuming at {0}", Format(start)));
                noSkipUntil = DateTime.Now.AddSeconds(3);
            }
            int height = maxHeight;
            string codecs = App.Config.Player.Codecs;
            string audio = audioTrack;
            ShowLoading(T("Loading…"), opaque: true);
            int hdmiDelay = App.Config.Player.HdmiAudioDelayMs;
            double initRate = sessionSpeed;
            (string initRoute, int initDelay, IntPtr created) = await DecoderAsync(() =>
            {
                if (System.Threading.Volatile.Read(ref closingFlag) != 0 ||
                    System.Threading.Volatile.Read(ref startGen) != gen)
                {
                    return ("", 0, IntPtr.Zero);
                }
                var target = ComputeAudioSyncTarget(hdmiDelay, streamPlaying: false);
                NativeCore.SetDefaultAudioDelay(target.delayMs);
                NativeCore.SetDefaultPlaybackRate(initRate);
                IntPtr p = NativeCore.PlayerCreateYouTube(window, w, h, item.Id, height, codecs, start, audio);
                if (p != IntPtr.Zero &&
                    (System.Threading.Volatile.Read(ref closingFlag) != 0 ||
                     System.Threading.Volatile.Read(ref startGen) != gen))
                {
                    NativeCore.PlayerDestroy(p);
                    return ("", 0, IntPtr.Zero);
                }
                return (target.route, target.delayMs, p);
            });
            if (closing || gen != startGen)
            {
                Release(created);
                return;
            }
            if (created == IntPtr.Zero)
            {
                playerHandle = null;
                ShowError(YouTube.LastPlayError());
                return;
            }
            playerHandle = new PlayerHandle(created);
            EnsureChrome();
            activeAudioRoute = initRoute;
            appliedAudioDelayMs = initDelay;
            seenAudioRouteSeq = System.Threading.Volatile.Read(ref audioRouteEventSeq);
            audioRouteFollowUpAt = DateTime.Now.AddMilliseconds(600);
            lastBtCheck = DateTime.Now;
            info = playerHandle.TryUse(p => YouTube.Playback(p)) ?? new PlaybackInfo();
            storyboard = StoryboardSpec.Parse(info.StoryboardSpec);
            ClearStoryboardCache();
            sbLastTime = null;
            ApplyHdrUiMode((info.Current != null && info.Current.Hdr) || info.ContainerHdr ||
                           info.ColorTransfer == 16 || info.ColorTransfer == 18);
            live = info.Live;
            if (item.IsList && info.Title.Length > 0)
            {
                SetTitle(info.Title);   // the card showed the list's name
            }
            SetMeta(MetaLine());
            if (details != null && details.ChannelId.Length == 0 && info.ChannelId.Length > 0)
            {
                details.ChannelId = info.ChannelId;   // the details answered first, without it
                ChipOf(Social.Subscribe).View.Show();
                UpdateSocial();
            }
            LayoutBars();
            rightButtons.Find(b => b.Action == Action.Audio).Available = info.AudioTracks.Count > 1;
            rightButtons.Find(b => b.Action == Action.Captions).Available = info.Captions.Count > 0;
            rightButtons.Find(b => b.Action == Action.Speed).Available = !live;
            rightButtons.Find(b => b.Action == Action.Loop).Available = !live;
            rightButtons.Find(b => b.Action == Action.Autoplay).Available = !live;
            LayoutRightButtons();
            RefreshChapters();
            if (!captionsAutoPicked)
            {
                captionsAutoPicked = true;
                AutoPickCaptions();
            }
            if (loadingShown)
            {
                SetTickInterval(25);
            }
            OnTick();
            // Defer suggestions and details until the player is created so ~3 MB of /next JSON never
            // competes with video startup over TV Wi-Fi.
            if (!initialized)
            {
                initialized = true;
                UiGuard.Fire("PlayerScreen.LoadSuggestions", LoadSuggestions);
                UiGuard.Fire("PlayerScreen.LoadDetails", LoadDetails);
            }
        }

        private void ShowError(PlayError e)
        {
            fatalError = true;
            HideChrome();
            ShowLoading("", opaque: true);
            spin?.Stop();
            spinner.Hide();
            stateLabel.MultiLine = true;
            stateLabel.Size = new Size(1600, 560);
            stateLabel.Position = new Position(160, 280);
            var (title, hint) = ErrorTexts(e);
            var lines = new List<string> { title };
            if (e.Reason.Length > 0)
            {
                lines.Add(e.Reason);
            }
            if (hint.Length > 0)
            {
                lines.Add(hint);
            }
            string code = e.Status.Length > 0 ? $"[{e.Status}] " : "";
            string diag = code + (e.Detail.Length > 0 && e.Detail != e.Reason ? e.Detail : "");
            diag = diag.Trim();
            if (diag.Length > 0)
            {
                lines.Add(diag);
            }
            lines.Add(T("Back to return"));
            stateLabel.Text = string.Join("\n\n", lines);
        }

        private static (string Title, string Hint) ErrorTexts(PlayError e)
        {
            switch (e.Kind)
            {
                case "login":
                    return e.SignedIn
                        ? (T("YouTube refused this video, even with your account"),
                           T("YouTube may be flagging your network as a bot. Wait a while, or restart your router to get a new IP address."))
                        : (T("YouTube asks you to sign in to watch this video"), T("Sign in from the Account screen, then try again."));
                case "age":
                    return (T("This video is age-restricted"),
                            e.SignedIn ? T("Your YouTube account must be age-verified to watch it.")
                                       : T("Sign in with an age-verified account, then try again."));
                case "upcoming":
                    return (T("This live has not started yet"), "");
                case "unplayable":
                    return (T("YouTube does not allow this video to be played here"), "");
                case "unavailable":
                    return (T("This video is unavailable"), "");
                case "rate_limited":
                    return (T("YouTube is receiving too many requests from your network"), T("Wait a few minutes, then try again."));
                case "http":
                    return (T("YouTube answered with an error ({0})", e.Status.Replace("HTTP_", "")), T("Try again later."));
                case "network":
                    return (T("Cannot reach YouTube"), T("Check the TV's internet connection."));
                case "formats":
                    return (T("No video format this TV can play"), T("Try other video codecs in Settings > Player."));
                case "player":
                    return (T("The TV's player refused this video"), "");
                default:
                    return (T("Cannot play this video"), "");
            }
        }

        // On HDR TVs the graphics plane is composited over the HDR video plane; dimming bright whites
        // and HUD opacity prevents the overlay from blasting at peak brightness over dark HDR scenes.
        private void ApplyHdrUiMode(bool hdr)
        {
            hdrUiMode = hdr;
            if (captionLabel != null)
            {
                captionLabel.TextColor = hdr ? new Color(0.62f, 0.62f, 0.62f, 0.92f) : Color.White;
            }
            chrome.Opacity = hdr ? 0.72f : 1.0f;
            if (panel != null)
            {
                panel.Opacity = hdr ? 0.82f : 1.0f;
            }
            /* Legacy NUI Stats for Nerds:
            if (statsLabel != null)
            {
                statsLabel.Opacity = hdr ? 0.75f : 1.0f;
            }
            */
            if (statsVisible)
            {
                lastStatsUiAt = default;
            }
            if (toast != null)
            {
                toast.Opacity = hdr ? 0.80f : 1.0f;
            }
            if (tooltip != null)
            {
                tooltip.BackgroundColor = hdr ? new Color(0.12f, 0.12f, 0.12f, 0.88f) : Theme.CardInfoFocused;
                tooltip.TextColor = hdr ? new Color(0.75f, 0.75f, 0.75f, 1.0f) : Theme.CardTextFocused;
            }
        }

        // "1,2 M de vues  •  12 mars 2023" (the card's texts until the player / details answer).
        private string MetaLine()
        {
            if (live || item.Live)
            {
                return "●  " + T("LIVE") + (string.IsNullOrEmpty(item.Views) ? "" : "  •  " + item.Views);
            }
            string views = FormatViews(info.Views);
            if (views.Length == 0)
            {
                views = item.Views ?? "";
            }
            string date = details != null && details.Date.Length > 0 ? details.Date : item.Published ?? "";
            return views.Length > 0 && date.Length > 0 ? views + "  •  " + date : views + date;
        }

        // Where to start: prefer our own exact saved position when this video has been played here
        // (so rewinding or replaying a finished video isn't overridden by a stale/higher YouTube WatchedPercent);
        // fall back to YouTube's card progress for videos watched on another device.
        internal static long ResumePoint(VideoItem v)
        {
            long duration = ParseDuration(v.Duration);
            long start;
            if (LocalStore.HasPosition(v.Id))
            {
                start = LocalStore.Progress(v.Id) >= 0.99 ? 0 : LocalStore.ResumePosition(v.Id);
            }
            else
            {
                start = v.WatchedPercent > 0 && v.WatchedPercent < 95 && duration > 0 ? duration * v.WatchedPercent / 100 : 0;
            }
            return start > 30000 && (duration <= 0 || start < duration - 30000) ? start : 0;
        }

        // "1:02:03" / "12:34" -> ms; 0 when not a duration ("EN DIRECT", "MIX"...).
        private static long ParseDuration(string text)
        {
            long ms = 0;
            foreach (string part in (text ?? "").Split(':'))
            {
                if (!int.TryParse(part, out int n))
                {
                    return 0;
                }
                ms = ms * 60 + n;
            }
            return ms * 1000;
        }

        // ---------------------------------------------------------------- actions row (channel, subscribe, like)

        private void SetTitle(string title)
        {
            title = title ?? "";
            titleLabel.Text = "  " + title + "  ";
            titleLabel.SizeWidth = Math.Min(ProgressWidth, Math.Max(100, (int)(title.Length * (Theme.BodySize + 2) * 0.54f) + 36));
        }

        private void SetMeta(string meta)
        {
            meta = meta ?? "";
            if (meta.Length == 0)
            {
                metaLabel.Hide();
                return;
            }
            metaLabel.Text = "  " + meta + "  ";
            metaLabel.SizeWidth = Math.Min(ProgressWidth, Math.Max(80, (int)(meta.Length * (Theme.SmallSize - 2) * 0.56f) + 32));
            metaLabel.Show();
        }

        private Chip AddChip(Social kind, string icon, string text, bool selectable = true)
        {
            var view = new View { Size = new Size(140, ChipH), Position = new Position(0, ActionsY),
                                  PivotPoint = Tizen.NUI.PivotPoint.Center, PositionUsesPivotPoint = false };
            Widgets.Round(view, ChipH / 2f);
            ImageView image = null;
            ImageView secondImage = null;
            if (kind == Social.Channel)
            {
                image = Widgets.Round(new ImageView { Size = new Size(24, 24), Position = new Position(6, 6), BackgroundColor = Theme.SurfaceHigh }, 12);
                secondImage = Widgets.Round(new ImageView { Size = new Size(24, 24), Position = new Position(22, 6), BackgroundColor = Theme.SurfaceHigh }, 12);
                secondImage.BorderlineWidth = 2f;
                secondImage.BorderlineColor = M3Surface;
                secondImage.Hide();
            }
            else if (icon != null)
            {
                image = new ImageView { ResourceUrl = Theme.Icon(icon), Size = new Size(20, 20), Position = new Position(12, 8) };
            }
            if (image != null)
            {
                view.Add(image);
            }
            if (secondImage != null)
            {
                view.Add(secondImage);
            }
            var label = Widgets.Label(text, Theme.SmallSize - 1, Theme.Text, 440, ChipH);
            label.VerticalAlignment = VerticalAlignment.Center;
            label.Position = new Position(image != null ? (kind == Social.Channel ? 36 : 38) : 16, 0);
            view.Add(label);
            chipsHost.Add(view);
            var chip = new Chip { Kind = kind, View = view, Image = image, SecondImage = secondImage, Label = label, Selectable = selectable };
            chips.Add(chip);
            return chip;
        }

        // Widths from the text length (a label's natural size is not known before layout), left to right.
        private void LayoutChips()
        {
            int x = ProgressX;
            foreach (Chip c in chips)
            {
                if (!c.View.Visibility)
                {
                    continue;
                }
                if (c.Kind == Social.Channel)
                {
                    c.Label.PositionX = c.SecondImage != null && c.SecondImage.Visibility ? 52 : 36;
                }
                string text = c.Label.Text ?? "";
                int textW = Math.Max(48, (int)Math.Ceiling(text.Length * (Theme.SmallSize - 1) * 0.66f) + 12);
                int naturalW = (int)c.Label.PositionX + textW + 14;
                int maxChannelW = c.SecondImage != null && c.SecondImage.Visibility ? 440 : 380;
                int maxW = c.Kind == Social.Channel ? maxChannelW : 240;
                int width = Math.Min(maxW, naturalW);
                c.Overflows = c.Kind == Social.Channel && naturalW > maxW;
                c.View.SizeWidth = width;
                c.Label.SizeWidth = width - c.Label.PositionX - 10;
                if (c.Overflows)
                {
                    c.Label.AutoScrollStopMode = AutoScrollStopMode.Immediate;
                    c.Label.Ellipsis = false;
                    c.Label.AutoScrollSpeed = 55;
                    c.Label.AutoScrollLoopCount = 2;
                    c.Label.AutoScrollGap = 48;
                    c.Label.EnableAutoScroll = chrome.Visibility;
                }
                else
                {
                    c.Label.EnableAutoScroll = false;
                    c.Label.Ellipsis = c.Kind == Social.Channel;
                }
                c.View.PositionX = x;
                x += width + 10;
            }
            RefreshChips();
        }

        private void SyncChannelMarquee(bool visible)
        {
            Chip ch = chips.Find(c => c.Kind == Social.Channel);
            if (ch != null && ch.Overflows)
            {
                ch.Label.EnableAutoScroll = visible;
            }
        }

        private void RefreshChips()
        {
            if (chipScaleAnim == null)
            {
                chipScaleAnim = new Animation(165);
            }
            else
            {
                chipScaleAnim.Stop();
                chipScaleAnim.Clear();
            }
            for (int i = 0; i < chips.Count; i++)
            {
                Chip c = chips[i];
                bool f = focus == Focus.Actions && i == chipIndex && c.Selectable;
                // Unfocused: Material 3 tonal pills, red "Subscribe" as on YouTube.
                Color bg = f ? Theme.CardInfoFocused
                             : c.Kind == Social.Subscribe && !c.Active ? Theme.Accent : M3Surface;
                c.View.BackgroundColor = bg;
                if (c.SecondImage != null)
                {
                    c.SecondImage.BorderlineColor = bg;
                }
                c.Label.TextColor = f ? Theme.CardTextFocused : Theme.Text;
                if (f) Widgets.Bold(c.Label); else Widgets.Regular(c.Label);
                Widgets.Round(c.View, f ? 14f : 21f);
                chipScaleAnim.AnimateTo(c.View, "Scale", f ? new Vector3(1.06f, 1.06f, 1f) : Vector3.One, Widgets.ExpressiveSpring);
            }
            if (chips.Count > 0)
            {
                chipScaleAnim.Play();
            }
        }

        private Chip ChipOf(Social kind)
        {
            Chip found = chips.Find(c => c.Kind == kind);
            if (found != null)
            {
                return found;
            }
            if (kind == Social.Subscribers)
            {
                found = AddChip(Social.Subscribers, null, "", selectable: false);
                found.View.Hide();
            }
            else if (kind == Social.Subscribe)
            {
                ChipOf(Social.Subscribers);
                found = AddChip(Social.Subscribe, null, T("Subscribe"));
                found.View.Hide();
            }
            else if (kind == Social.Like)
            {
                ChipOf(Social.Subscribe);
                found = AddChip(Social.Like, "thumb_up", "", selectable: false);
                found.View.Hide();
            }
            return found;
        }

        private void MoveChip(int delta)
        {
            int i = chipIndex;
            do
            {
                i += delta;
            }
            while (i >= 0 && i < chips.Count && (!chips[i].View.Visibility || !chips[i].Selectable));
            if (i >= 0 && i < chips.Count)
            {
                chipIndex = i;
            }
            RefreshChips();
        }

        private async Task LoadDetails()
        {
            VideoDetails d = await YouTube.Details(item.Id, Scope);
            if (closing || d.Error != null)
            {
                return;
            }
            EnsureChrome();
            details = d;
            RefreshChapters();
            if (d.ChannelId.Length == 0)
            {
                d.ChannelId = info.ChannelId ?? "";   // videoDetails.channelId from the player answer
            }
            SetMeta(MetaLine());
            Chip channel = ChipOf(Social.Channel);
            bool multiChannel = d.Channels != null && d.Channels.Count >= 2;
            string channelLabel = d.Channel;
            if (multiChannel && string.IsNullOrEmpty(channelLabel))
            {
                channelLabel = d.Channels.Count == 2
                    ? d.Channels[0].Name + " & " + d.Channels[1].Name
                    : d.Channels[0].Name + " & " + T("{0} more", d.Channels.Count - 1);
            }
            if (channelLabel.Length > 0)
            {
                channel.Label.Text = channelLabel;
            }
            Chip subs = ChipOf(Social.Subscribers);
            subs.Label.Text = d.Subscribers;
            Widgets.SetVisible(subs.View, !multiChannel && d.Subscribers.Length > 0);
            string firstAvatar = multiChannel && !string.IsNullOrEmpty(d.Channels[0].Avatar)
                ? d.Channels[0].Avatar
                : d.ChannelAvatar;
            if (!string.IsNullOrEmpty(firstAvatar))
            {
                Widgets.RoundedImage(channel.Image, firstAvatar, 12, 24, 24);
            }
            if (channel.SecondImage != null)
            {
                if (multiChannel)
                {
                    if (!string.IsNullOrEmpty(d.Channels[1].Avatar))
                    {
                        Widgets.RoundedImage(channel.SecondImage, d.Channels[1].Avatar, 12, 24, 24);
                    }
                    channel.SecondImage.Show();
                }
                else
                {
                    channel.SecondImage.Hide();
                }
            }
            Chip sub = ChipOf(Social.Subscribe);
            sub.Active = d.Subscribed == 1;
            Widgets.SetVisible(sub.View, !multiChannel && d.ChannelId.Length > 0);
            if (chipIndex < 0 || chipIndex >= chips.Count || !chips[chipIndex].View.Visibility || !chips[chipIndex].Selectable)
            {
                chipIndex = 0;
            }
            UpdateSocial();
        }

        // Texts and states of the subscribe chip and read-only like-count badge from `details`.
        private void UpdateSocial()
        {
            Chip sub = ChipOf(Social.Subscribe), like = ChipOf(Social.Like);
            sub.Label.Text = sub.Active ? T("Subscribed") : T("Subscribe");
            like.Label.Text = details.LikeCount;
            Widgets.SetVisible(like.View, details.LikeCount.Length > 0);
            LayoutChips();
        }

        private void ActivateChip(Chip c)
        {
            if (!c.Selectable)
            {
                return;
            }
            if (c.Kind == Social.Channel)
            {
                if (details?.Channels != null)
                {
                    var valid = details.Channels.FindAll(ch => !string.IsNullOrEmpty(ch.Id));
                    if (valid.Count >= 2)
                    {
                        OpenChannelPicker(valid);
                        return;
                    }
                }
                string id = details != null && details.ChannelId.Length > 0 ? details.ChannelId : info.ChannelId;
                if (string.IsNullOrEmpty(id))
                {
                    Toast(T("Channel unavailable"));
                    return;
                }
                string name = details != null && details.Channel.Length > 0 ? details.Channel : item.Channel;
                App.Replace(new ChannelScreen(App, id, name, details?.ChannelAvatar, details?.Subscribed ?? -1));
                return;
            }
            if (!signedIn)
            {
                Toast(T("Sign in (Account menu) to subscribe"));
                return;
            }
            if (details == null || socialBusy)
            {
                return;
            }
            UiGuard.Fire("PlayerScreen.social", () => ToggleSubscribe(c));
        }

        private async Task ToggleSubscribe(Chip c)
        {
            string channelId = details.ChannelId.Length > 0 ? details.ChannelId : (info.ChannelId ?? "");
            if (channelId.Length == 0)
            {
                Toast(T("Channel unavailable"));
                return;
            }
            socialBusy = true;
            bool subscribe = !c.Active;
            c.Active = subscribe;   // optimistic
            UpdateSocial();
            string error = await YouTube.Subscribe(channelId, subscribe, Scope);
            socialBusy = false;
            if (closing)
            {
                return;
            }
            if (error != null)
            {
                c.Active = !subscribe;
                UpdateSocial();
                Toast(T("Subscription failed"));
                return;
            }
            details.ChannelId = channelId;
            details.Subscribed = subscribe ? 1 : 0;
            App.Home.InvalidateRows();
            Toast(subscribe ? T("Subscription added") : T("Subscription removed"));
        }

        private bool loadingShown = true;
        private Func<bool> tickCallback;

        private bool TickStep()
        {
            OnTick();
            return !closing;
        }

        private void ShowLoading(string text, bool opaque)
        {
            loadingShown = true;
            stateLabel.Text = text;
            stateLabel.Show();
            if (!spinner.Visibility)
            {
                spinner.Show();
                if (spin == null)
                {
                    spin = new Animation(900) { Looping = true };
                    spin.AnimateBy(spinner, "Orientation", new Rotation(new Radian(new Degree(360f)), PositionAxis.Z));
                }
                spin.Play();
            }
            if (opaque)
            {
                backdrop.Show();
                SetTickInterval(playerHandle != null ? 25u : 80u);
            }
        }

        private uint tickIntervalMs;

        private void SetTickInterval(uint ms)
        {
            if (closing || (tick != null && tickIntervalMs == ms))
            {
                return;
            }
            if (tick != null)
            {
                tick.Stop();
                tick.Dispose();
            }
            tickIntervalMs = ms;
            tickCallback ??= TickStep;
            tick = new Timer(ms);
            tick.Tick += (s, e) => UiGuard.Tick("PlayerScreen.OnTick", tickCallback);
            tick.Start();
        }

        private void UpdateIdleTickRate()
        {
            if (closing || loadingShown)
            {
                return;
            }
            bool busy = chrome.Visibility ||
                        // Legacy NUI Stats for Nerds kept NUI ticking at 250 ms; Wayland subsurface runs independently.
                        // (statsLabel != null && statsLabel.Visibility) ||
                        (toast != null && toast.Visibility) ||
                        actionHudShown ||
                        focus == Focus.UpNext ||
                        pendingSeekMs >= 0 ||
                        seekingTargetMs >= 0 ||
                        stats.Seeking != 0 ||
                        System.Threading.Volatile.Read(ref seekingInFlight) > 0;
            if (busy)
            {
                SetTickInterval(250);
                return;
            }
            if (stats.State == 4)
            {
                SetTickInterval(1000);
                return;
            }
            long nearWindowMs = (long)Math.Round(2500.0 * Math.Max(1.0, sessionSpeed));
            bool nearEnd = !live && stats.DurationMs > 0 && stats.DurationMs - stats.PositionMs <= nearWindowMs;
            bool nearSegment = false;
            if (!live && segments.Count > 0 && stats.State == 3)
            {
                long pos = stats.PositionMs;
                foreach (SkipSegment s in segments)
                {
                    if (!s.Done && s.EndMs > pos && s.StartMs - pos <= nearWindowMs)
                    {
                        nearSegment = true;
                        break;
                    }
                }
            }
            SetTickInterval((nearEnd || nearSegment) ? 250u : 500u);
        }

        private void HideLoading()
        {
            if (!loadingShown)
            {
                return;
            }
            loadingShown = false;
            stateLabel.Hide();
            spinner.Hide();
            spin?.Stop();
            backdrop.Hide();
            SetTickInterval(250);
            if (poster != null)
            {
                backdrop.Remove(poster);
                poster.Dispose();
                poster = null;
            }
        }

        private async Task LoadSuggestions()
        {
            if (closing || IsDisposed)
            {
                return;
            }
            int nextY = SuggestionsY;
            if (InList)
            {
                string title = item.Kind == "mix" || item.PlaylistId.StartsWith("RD") ? T("Up next in the mix") : T("Up next in the playlist");
                playlistRow = new FeedRow(title, c => YouTube.Playlist(item.Id, item.PlaylistId, Scope), 1920 - 40)
                {
                    Position = new Position(40, nextY),
                };
                playlistRow.SetShown(false);
                chrome.Add(playlistRow);
                nextY += Theme.RowHeight;
            }
            suggestions = new FeedRow(T("Suggested videos"), c => YouTube.Related(item.Id, c, Scope), 1920 - 40)
            {
                Position = new Position(40, nextY),
            };
            suggestions.SetShown(false);
            chrome.Add(suggestions);
            if (playlistRow != null)
            {
                await Task.WhenAll(playlistRow.Load(), suggestions.Load());
            }
            else
            {
                await suggestions.Load();
            }
        }

        private async Task LoadSegments()
        {
            List<SkipSegment> list = await YouTube.SponsorSegments(item.Id, Scope);
            if (closing || Scope.IsCancelled)
            {
                return;
            }
            list.RemoveAll(s => App.Config.ModeFor(s.Category) == SkipMode.Off);
            segments = list;
        }

        public override void OnHide()
        {
            Close();
            Window.Default.BackgroundColor = Color.Black;
        }

        public override void OnPause()
        {
            // Leaving the app (Home button...): give the decoder back, return to the previous screen
            // without waking the underlying screen's timers while backgrounded (OnResume will show it).
            App.Pop(showBelow: false);
        }

        public override void OnDestroy()
        {
            Close();
            base.OnDestroy();
            playlistRow?.Dispose();
            playlistRow = null;
            suggestions?.Dispose();
            suggestions = null;
            commentsPanel?.Dispose();
            panel?.Dispose();
            if (upNext != null)
            {
                upNext.Dispose();
                upNext = null;
            }
        }

        private void Close()
        {
            if (closing)
            {
                return;
            }
            closing = true;
            if (chromePump != null)
            {
                UiWork.Cancel(chromePump);
            }
            lock (seekLock)
            {
                queuedSeekMs = -1;
            }
            runtimeStatsTag = null;
            tlsStatsTag = null;
            System.Threading.Volatile.Write(ref closingFlag, 1);
            System.Threading.Interlocked.Increment(ref startGen);
            CancelScope();
            NativeCore.PlayerCancelPending();
            NativeCore.HudHide();
            commentsPanel?.Close();
            if (tick != null)
            {
                tick.Stop();
                tick.Dispose();
                tick = null;
            }
            if (captionTick != null)
            {
                captionTick.Stop();
                captionTick.Dispose();
                captionTick = null;
            }
            if (spin != null)
            {
                spin.Stop();
                spin.Dispose();
                spin = null;
            }
            if (slide != null)
            {
                slide.Stop();
                slide.Dispose();
                slide = null;
            }
            if (chromeFade != null)
            {
                chromeFade.Stop();
                chromeFade.Dispose();
                chromeFade = null;
            }
            if (chipScaleAnim != null)
            {
                chipScaleAnim.Stop();
                chipScaleAnim.Dispose();
                chipScaleAnim = null;
            }
            if (btnScaleAnim != null)
            {
                btnScaleAnim.Stop();
                btnScaleAnim.Dispose();
                btnScaleAnim = null;
            }
            if (actionHudAnim != null)
            {
                actionHudAnim.Stop();
                actionHudAnim.Dispose();
                actionHudAnim = null;
            }
            if (tooltipAnim != null)
            {
                tooltipAnim.Stop();
                tooltipAnim.Dispose();
                tooltipAnim = null;
            }
            StopHoldSeek();
            StopTapSeekTimer();
            SavePosition();
            PlayerHandle old = playerHandle;
            playerHandle = null;
            old?.MarkClosing();
            Release(old);
        }

        private void SavePosition()
        {
            if (playerHandle != null && playerHandle.IsAlive && stats.DurationMs > 0)
            {
                LocalStore.SavePosition(item.Id, stats.Eos != 0 ? stats.DurationMs : stats.PositionMs, stats.DurationMs);
            }
        }

        internal static void Release(IntPtr p)
        {
            if (p != IntPtr.Zero)
            {
                Decoder(() => NativeCore.PlayerDestroy(p));
            }
        }

        private static void Release(PlayerHandle handle)
        {
            if (handle == null)
            {
                return;
            }
            Decoder(handle.Destroy);
        }

        // The TV has one video decoder: player creation and teardown run one after the other on
        // this chain, so a new player never starts while another still holds the decoder.
        // UI thread only (lastTeardown is not locked). A failing step does not break the chain.
        internal static void Decoder(System.Action work)
        {
            Task previous = lastTeardown;
            lastTeardown = Task.Run(async () =>
            {
                try
                {
                    await previous;
                }
                catch (Exception)
                {
                    // logged by the step that failed
                }
                try
                {
                    work();
                }
                catch (Exception e)
                {
                    Tizen.Log.Error("forgetube", "decoder step: " + e.Message);
                }
            });
        }

        private static Task<T> DecoderAsync<T>(Func<T> work)
        {
            Task previous = lastTeardown;
            Task<T> next = Task.Run(async () =>
            {
                try
                {
                    await previous;
                }
                catch (Exception)
                {
                    // logged by the step that failed
                }
                return work();
            });
            lastTeardown = next;
            return next;
        }

        internal static void WaitPendingTeardown(int timeoutMs = 1500)
        {
            try
            {
                lastTeardown.Wait(timeoutMs);
            }
            catch (Exception)
            {
            }
        }

        // Quality / audio track change: same video, new player at the current position.
        private void Restart()
        {
            SavePosition();
            long pos = stats.PositionMs;
            System.Threading.Interlocked.Increment(ref startGen);
            NativeCore.PlayerCancelPending();
            PlayerHandle old = playerHandle;
            playerHandle = null;
            old?.MarkClosing();
            Release(old);
            resumeMs = pos;
            ended = false;
            StopTapSeekTimer();
            pendingSeekMs = -1;
            seekingTargetMs = -1;
            lock (seekLock)
            {
                queuedSeekMs = -1;
            }
            ExitChapterSeekMode();
            ClearMarks();
            ClearChapterMarks();
            UiGuard.Fire("PlayerScreen.Start", Start);
        }

        // ---------------------------------------------------------------- per tick

        private void OnTick()
        {
            if (closing)
            {
                return;
            }
            using var _prof = Util.Prof.Scope("ui.Player.OnTick");
            DateTime now = DateTime.Now;
            PlayerHandle h = playerHandle;
            bool hasPlayer = h != null && h.TryGetStats(out stats);
            if (hasPlayer)
            {
                if (stats.State < 0)
                {
                    PlayError pe = YouTube.LastPlayError();
                    if (string.IsNullOrEmpty(pe.Detail) && string.IsNullOrEmpty(pe.Reason))
                    {
                        pe.Detail = T("Playback failed");
                    }
                    ShowError(pe);
                    return;
                }
                bool seekBusy = System.Threading.Volatile.Read(ref seekingInFlight) > 0 || stats.Seeking != 0;
                if (seekingTargetMs >= 0 && !seekBusy && (Math.Abs(stats.PositionMs - seekingTargetMs) < 3000 || now > seekingUntil))
                {
                    seekingTargetMs = -1;
                }
                long videoAheadMs = Math.Max(0, stats.VideoSubmittedMs - stats.PositionMs) + stats.VideoQueuedMs;
                long audioAheadMs = Math.Max(0, stats.AudioSubmittedMs - stats.PositionMs) + stats.AudioQueuedMs;
                bool starved = (stats.State != 3 && stats.State != 4) || videoAheadMs < 1000 || audioAheadMs < 1000;
                if (seekBusy || (seekingTargetMs >= 0 && starved))
                {
                    if (stats.Reconnecting != 0 && now > seekingUntil)
                    {
                        ShowLoading(T("Reconnecting…"), opaque: false);
                    }
                    else
                    {
                        ShowLoading("", opaque: false);
                    }
                }
                else if (stats.Reconnecting != 0 && starved)
                {
                    ShowLoading(T("Reconnecting…"), opaque: false);   // over the last frame
                }
                else if (stats.State == 3 || stats.State == 4)
                {
                    HideLoading();
                }
                if (stats.State == 3 && !playbackStarted)
                {
                    playbackStarted = true;
                    Util.Prof.RecordTicks("ui.Player.ClickToPlay", createdTicks);
                    chromeUntil = now.AddSeconds(App.Config.Player.OsdTimeoutSeconds);
                    audioRouteFollowUpAt = now.AddMilliseconds(500);
                }
                if (stats.State == 3 && (now - lastSave).TotalSeconds > 10)
                {
                    lastSave = now;
                    LocalStore.SavePosition(item.Id, stats.PositionMs, stats.DurationMs, flush: false);
                }
                if (stats.State == 3 && !live && !Loop &&
                    stats.DurationMs > 0 && stats.DurationMs - stats.PositionMs <= 6000)
                {
                    VideoItem upcoming = InList ? playlistRow?.FirstItem : (autoplay ? suggestions?.FirstItem : null);
                    if (upcoming != null)
                    {
                        PreloadNext(upcoming);
                    }
                }
                int curRouteSeq = System.Threading.Volatile.Read(ref audioRouteEventSeq);
                if (curRouteSeq != seenAudioRouteSeq)
                {
                    seenAudioRouteSeq = curRouteSeq;
                    lastBtCheck = default;
                    audioRouteFollowUpAt = now.AddMilliseconds(650);
                }
                if (audioRouteFollowUpAt != default && now >= audioRouteFollowUpAt)
                {
                    audioRouteFollowUpAt = default;
                    lastBtCheck = default;
                }
                if ((now - lastBtCheck).TotalSeconds >= 4)
                {
                    SyncBluetoothAudioDelay(now);
                }
            }
            if (pendingSeekMs >= 0 && !longPressSeeking && heldSeekDir == 0 && (now - pendingSeekAt).TotalMilliseconds > TapSeekCommitMs)
            {
                CommitSeek();
            }
            if (actionHudShown && pendingSeekMs < 0 && now > actionHudUntil)
            {
                HideActionHud();
            }
            if (sbLoadedSheet >= 0 && !sbShown && (now - sbIdleAt).TotalSeconds >= 10)
            {
                ClearStoryboardCache();
            }
            CheckSegments(now);
            if (chromeBuilt)
            {
                DrawMarks();
                DrawChapterMarks();
            }
            // Controls hide on their own while playing (not while paused, nor in a panel / the suggestions / chapter seek mode).
            if ((focus == Focus.Hidden || focus == Focus.Actions || focus == Focus.Timeline || focus == Focus.Buttons) && chrome.Visibility && stats.State == 3 && now > chromeUntil && pendingSeekMs < 0 && !chapterSeekMode)
            {
                HideChrome();
            }
            if (chromeBuilt)
            {
                UpdateChrome(now);
            }
            if (statsVisible && (focus == Focus.Panel || focus == Focus.Comments))
            {
                NativeCore.HudHide();
                lastStatsUiAt = default;
            }
            else if (statsVisible && hasPlayer &&
                (lastStatsUiAt == default || (now - lastStatsUiAt).TotalMilliseconds >= 1000))
            {
                lastStatsUiAt = now;
                RequestSystemStatsSample(now);
                string sysLine = System.Threading.Volatile.Read(ref sysStatsLine);
                string vRate = stats.VideoBitrateKbps > 0
                    ? (info.Current != null && info.Current.Bitrate > 0
                        ? $" · {stats.VideoBitrateKbps} kb/s (avg {info.Current.Bitrate / 1000})"
                        : $" · {stats.VideoBitrateKbps} kb/s")
                    : (info.Current != null && info.Current.Bitrate > 0 ? $" · {info.Current.Bitrate / 1000} kb/s" : "");
                string aRate = info.AudioBitrate > 0 ? $" · {info.AudioBitrate / 1000} kb/s" : "";
                string aDsp = stats.DspBits > 0
                    ? $" -> PCM{stats.DspBits}" + (stats.DspHf == 1 ? "+HF16" : stats.DspHf == 2 ? "+HF12" : "")
                    : " -> HW";
                string delayTag = appliedAudioDelayMs != 0
                    ? $" | {(activeAudioRoute.Length > 0 ? activeAudioRoute : "sync")} {(appliedAudioDelayMs > 0 ? "+" : "")}{appliedAudioDelayMs}ms"
                    : "";
                tlsStatsTag ??= NativeCore.TlsInfo();
                string tlsTag = tlsStatsTag;
                runtimeStatsTag ??= $"Tizen {BugReport.TizenVersion} · .NET {Environment.Version}";
                string catchupTag = (stats.DroppedVideoCatchup > 0 || stats.DroppedAudioCatchup > 0)
                    ? $" (cu v{stats.DroppedVideoCatchup}/a{stats.DroppedAudioCatchup})"
                    : "";
                string statsText =
                    (info.Current != null ? QualityLabel(info.Current) : $"{maxHeight}p") + vRate +
                    (info.AudioCodec.Length > 0 ? $" | {AudioCodecLabel(info.AudioCodec)}{aRate}{aDsp}" : "") +
                    (sessionSpeed != 1.0 ? $" · {sessionSpeed:0.##}x" : "") +
                    (info.AudioTrack.Length > 0 ? $" | {info.AudioTrack}" : "") + delayTag + "\n" +
                    $"{PipelineTag(info)} | v{BugReport.AppVersion} | {runtimeStatsTag}" + (tlsTag.Length > 0 ? $" | {tlsTag}" : "") + "\n" +
                    $"buf v{stats.VideoQueuedMs / 1000.0:F1}s a{stats.AudioQueuedMs / 1000.0:F1}s | drop {stats.DroppedFrames}{catchupTag} | stalls {stats.Stalls} | err {stats.Errors}" +
                    (sysLine.Length > 0 ? "\n" + sysLine.TrimStart() : "");
                // Legacy NUI Stats for Nerds:
                // statsLabel.Text = "  " + statsText.Replace("\n", "\n  ");
                NativeCore.HudUpdate(App.EcoreWindow, statsText, hdrUiMode ? 0.75f : 1.0f);
            }
            if (toast != null && toast.Visibility && now > toastUntil)
            {
                toast.Hide();
            }
            UpdateIdleTickRate();
            if (focus == Focus.UpNext)
            {
                double secsLeft = (upNextAt - now).TotalSeconds;
                if (secsLeft <= 1.25)
                {
                    PreloadNext(upNextItem);
                }
                int left = (int)Math.Ceiling(secsLeft);
                upNextCountdown.Text = T("Playing in {0} s", Math.Max(0, left));
                if (left <= 0)
                {
                    App.Replace(new PlayerScreen(App, upNextItem));
                }
            }
            if (stats.Eos != 0 && !closing && !ended)
            {
                ended = true;
                OnEnded();
            }
        }

        private static bool cpuFreqProbed;
        private static string cpuFreqPath;
        private static string cpuCoreTag = "";

        private static string ArmCoreName(string partHex)
        {
            switch (partHex.ToLowerInvariant())
            {
                case "0xd03": return "A53";
                case "0xd04": return "A35";
                case "0xd05": return "A55";
                case "0xd07": return "A57";
                case "0xd08": return "A72";
                case "0xd09": return "A73";
                case "0xd0a": return "A75";
                case "0xd0b": return "A76";
                case "0xd0d": return "A77";
                case "0xd41": return "A78";
                case "0xd46": return "A510";
                case "0xd47": return "A710";
                case "0xd4d": return "A715";
                case "0xd80": return "A520";
                case "0xd81": return "A720";
                default: return partHex;
            }
        }

        private static string ProbeCpuCoreTag()
        {
            try
            {
                var partCounts = new Dictionary<string, int>(StringComparer.OrdinalIgnoreCase);
                var partOrder = new List<string>();
                bool hasAes = false;
                foreach (string line in File.ReadLines("/proc/cpuinfo"))
                {
                    int colon = line.IndexOf(':');
                    if (colon <= 0) continue;
                    string key = line.Substring(0, colon).Trim();
                    string val = line.Substring(colon + 1).Trim();
                    if (key.Equals("CPU part", StringComparison.OrdinalIgnoreCase) && val.Length > 0)
                    {
                        string name = ArmCoreName(val);
                        if (!partCounts.ContainsKey(name))
                        {
                            partOrder.Add(name);
                            partCounts[name] = 0;
                        }
                        partCounts[name]++;
                    }
                    else if (!hasAes && key.Equals("Features", StringComparison.OrdinalIgnoreCase))
                    {
                        foreach (string tok in val.Split(' ', StringSplitOptions.RemoveEmptyEntries))
                        {
                            if (tok.Equals("aes", StringComparison.OrdinalIgnoreCase))
                            {
                                hasAes = true;
                                break;
                            }
                        }
                    }
                }
                if (partOrder.Count == 0) return "";
                var parts = new List<string>(partOrder.Count);
                foreach (string name in partOrder)
                {
                    parts.Add($"{partCounts[name]}x{name}");
                }
                return " " + string.Join("+", parts) + (hasAes ? "+aes" : "");
            }
            catch (Exception)
            {
                return "";
            }
        }

        private static bool TryReadLeadingLong(string path, out long value)
        {
            value = 0;
            try
            {
                string raw = File.ReadAllText(path).Trim();
                int len = 0;
                while (len < raw.Length && char.IsDigit(raw[len])) len++;
                return len > 0 && long.TryParse(raw.AsSpan(0, len), out value);
            }
            catch (Exception)
            {
                return false;
            }
        }

        private static void EnsureCpuFreqProbed()
        {
            if (cpuFreqProbed) return;
            cpuFreqProbed = true;
            cpuCoreTag = ProbeCpuCoreTag();
            foreach (string p in new[] { "/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq", "/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_cur_freq" })
            {
                if (TryReadLeadingLong(p, out long khz) && khz > 0)
                {
                    cpuFreqPath = p;
                    break;
                }
            }
        }

        private void RequestSystemStatsSample(DateTime now)
        {
            if (System.Threading.Interlocked.CompareExchange(ref sysSampleInFlight, 1, 0) != 0)
            {
                return;
            }
            Task.Run(() =>
            {
                try
                {
                    SampleSystemStats(now);
                }
                finally
                {
                    System.Threading.Interlocked.Exchange(ref sysSampleInFlight, 0);
                }
            });
        }

        private void SampleSystemStats(DateTime now)
        {
            double elapsedMs = (now - lastSysSampleAt).TotalMilliseconds;
            if (lastSysSampleAt != default && elapsedMs < 900)
            {
                return;
            }
            EnsureCpuFreqProbed();
            try
            {
                using Process proc = Process.GetCurrentProcess();
                TimeSpan cpuTime = proc.TotalProcessorTime;
                double appCpu = 0;
                if (lastSysSampleAt != default && elapsedMs > 0)
                {
                    appCpu = (cpuTime - lastProcCpu).TotalMilliseconds / (elapsedMs * Math.Max(1, Environment.ProcessorCount)) * 100.0;
                    appCpu = Math.Clamp(appCpu, 0.0, 100.0);
                }
                lastProcCpu = cpuTime;

                double sysCpu = -1;
                string perCoreText = "";
                try
                {
                    using var sr = new StreamReader("/proc/stat");
                    var corePcts = new List<string>(8);
                    string line;
                    while ((line = sr.ReadLine()) != null)
                    {
                        if (!line.StartsWith("cpu"))
                        {
                            break;
                        }
                        string[] parts = line.Split(' ', StringSplitOptions.RemoveEmptyEntries);
                        if (parts.Length < 5)
                        {
                            continue;
                        }
                        long total = 0, idle = 0;
                        for (int i = 1; i < parts.Length; i++)
                        {
                            if (long.TryParse(parts[i], out long v))
                            {
                                total += v;
                                if (i == 4 || i == 5) idle += v;
                            }
                        }
                        if (parts[0] == "cpu")
                        {
                            if (lastSysSampleAt != default && total > lastSysTotalCpu)
                            {
                                long dTotal = total - lastSysTotalCpu;
                                long dIdle = idle - lastSysIdleCpu;
                                sysCpu = Math.Clamp((double)(dTotal - dIdle) / dTotal * 100.0, 0.0, 100.0);
                            }
                            lastSysTotalCpu = total;
                            lastSysIdleCpu = idle;
                        }
                        else if (int.TryParse(parts[0].AsSpan(3), out int coreIdx) && coreIdx >= 0 && coreIdx < 64)
                        {
                            if (coreIdx >= lastCoreTotalCpu.Length)
                            {
                                int newLen = coreIdx + 1;
                                Array.Resize(ref lastCoreTotalCpu, newLen);
                                Array.Resize(ref lastCoreIdleCpu, newLen);
                            }
                            if (lastSysSampleAt != default && lastCoreTotalCpu[coreIdx] > 0 && total > lastCoreTotalCpu[coreIdx])
                            {
                                long dTotal = total - lastCoreTotalCpu[coreIdx];
                                long dIdle = idle - lastCoreIdleCpu[coreIdx];
                                double pct = Math.Clamp((double)(dTotal - dIdle) / dTotal * 100.0, 0.0, 100.0);
                                corePcts.Add($"{pct:F0}");
                            }
                            lastCoreTotalCpu[coreIdx] = total;
                            lastCoreIdleCpu[coreIdx] = idle;
                        }
                    }
                    if (corePcts.Count > 0)
                    {
                        perCoreText = " [" + string.Join("/", corePcts) + "%]";
                    }
                }
                catch (Exception)
                {
                }

                double appMb = proc.WorkingSet64 / (1024.0 * 1024.0);
                double gcMb = GC.GetTotalMemory(false) / (1024.0 * 1024.0);
                double sysUsedMb = -1, sysTotalMb = -1;
                try
                {
                    long memTotalKb = -1, memAvailKb = -1;
                    foreach (string line in File.ReadLines("/proc/meminfo"))
                    {
                        if (line.StartsWith("MemTotal:"))
                        {
                            long.TryParse(line.AsSpan(9).Trim().TrimEnd("kB".AsSpan()).Trim(), out memTotalKb);
                        }
                        else if (line.StartsWith("MemAvailable:"))
                        {
                            long.TryParse(line.AsSpan(13).Trim().TrimEnd("kB".AsSpan()).Trim(), out memAvailKb);
                        }
                        if (memTotalKb >= 0 && memAvailKb >= 0) break;
                    }
                    if (memTotalKb > 0 && memAvailKb >= 0)
                    {
                        sysTotalMb = memTotalKb / 1024.0;
                        sysUsedMb = (memTotalKb - memAvailKb) / 1024.0;
                    }
                }
                catch (Exception)
                {
                }

                string cpuFreqText = (cpuFreqPath != null && TryReadLeadingLong(cpuFreqPath, out long cpuKhz) && cpuKhz > 0)
                    ? $" @{cpuKhz / 1_000_000.0:F2}GHz"
                    : "";
                string cpuText = (sysCpu >= 0 ? $"cpu{cpuCoreTag}  app {appCpu:F1}%  sys {sysCpu:F1}%{perCoreText}" : $"cpu{cpuCoreTag}  app {appCpu:F1}%") + cpuFreqText;
                string memText = sysTotalMb > 0
                    ? $"mem  {sysUsedMb:F0}/{sysTotalMb:F0} MB (app {appMb:F0} MB, gc {gcMb:F0} MB)"
                    : $"mem  app {appMb:F0} MB (gc {gcMb:F0} MB)";
                System.Threading.Volatile.Write(ref sysStatsLine, $"  {cpuText}   {memText}");
                lastSysSampleAt = now;
            }
            catch (Exception)
            {
            }
        }

        private void OnEnded()
        {
            captionLabel?.Hide();
            if (commentsPanel != null && commentsPanel.EntryOpen)
            {
                return;   // writing a comment: stays on the finished video
            }
            if (focus == Focus.Comments)
            {
                CloseCommentsSplit();
            }
            if (Loop)
            {
                App.Replace(new PlayerScreen(App, item, 0, maxHeight));
            }
            else if (InList && playlistRow?.FirstItem != null)
            {
                App.Replace(new PlayerScreen(App, playlistRow.FirstItem));
            }
            else if (!live && autoplay && suggestions?.FirstItem != null)
            {
                ShowUpNext(suggestions.FirstItem);
            }
            else
            {
                // Stays on the finished video with its info and controls (replay, suggestions); Back leaves.
                buttonIndex = buttons.IndexOf(playButton);
                ShowChrome(Focus.Buttons);
            }
        }

        private void UpdateChrome(DateTime now)
        {
            if (!chrome.Visibility)
            {
                return;
            }
            Widgets.SetVisible(clockLabel, App.Config.Player.ShowClock);
            if (now.Hour != lastClockHour || now.Minute != lastClockMin)
            {
                lastClockHour = now.Hour;
                lastClockMin = now.Minute;
                clockLabel.Text = now.ToString("HH:mm");
            }
            string icon = stats.State == 4 || ended ? "play" : "pause";
            if (icon != lastPlayIcon)
            {
                lastPlayIcon = icon;
                playButton.Icon.ResourceUrl = Theme.Icon(icon);
            }
            if (live)
            {
                progressFill.SizeWidth = ProgressWidth;
                playhead.PositionX = ProgressX + ProgressWidth - 5;
                string liveText = "● " + T("LIVE");
                if (lastTimeText != liveText)
                {
                    lastTimeText = liveText;
                    timeLabel.Text = liveText;
                }
                if (lastDurationText != "")
                {
                    lastDurationText = "";
                    durationLabel.Text = "";
                }
                return;
            }
            long pos = pendingSeekMs >= 0 ? pendingSeekMs : seekingTargetMs >= 0 ? seekingTargetMs : stats.PositionMs;
            long dur = Math.Max(stats.DurationMs, 1);
            float fill = (float)(ProgressWidth * Math.Min(1.0, pos / (double)dur));
            progressFill.SizeWidth = fill;
            if (!chapterSeekMode)
            {
                playhead.PositionX = ProgressX + fill - 5;
            }
            string timeText = pendingSeekMs >= 0 ? $"{Format(pos)}   ({SignedSeconds(pendingSeekMs - stats.PositionMs)})" : Format(pos);
            if (lastTimeText != timeText)
            {
                lastTimeText = timeText;
                timeLabel.Text = timeText;
            }
            string durText = Format(stats.DurationMs);
            if (lastDurationText != durText)
            {
                lastDurationText = durText;
                durationLabel.Text = durText;
            }
            if (focus == Focus.Buttons)
            {
                UpdateTooltip();
            }
        }

        // ---------------------------------------------------------------- subtitles

        // Turns on the subtitles of the preferred language (Settings), translating another track if allowed.
        private void AutoPickCaptions()
        {
            string lang = App.Config.Player.CaptionLang;
            if (lang.Length == 0 || info.Captions.Count == 0)
            {
                return;
            }
            CaptionTrack exact = info.Captions.Find(c => !c.Auto && Languages.Base(c.Lang) == lang)
                                 ?? info.Captions.Find(c => Languages.Base(c.Lang) == lang);
            if (exact != null)
            {
                SetCaptions(new CaptionChoice { Track = exact }, false);
                return;
            }
            CaptionChoice translated = TranslationChoice(lang);
            if (App.Config.Player.CaptionTranslate && translated != null)
            {
                SetCaptions(translated, false);
            }
        }

        // A track YouTube can machine-translate to `lang` (a human-made one when possible).
        private CaptionChoice TranslationChoice(string lang)
        {
            string code = null;
            foreach (string c in info.Translations.Keys)
            {
                if (c == lang || (code == null && Languages.Base(c) == lang))
                {
                    code = c;
                }
            }
            CaptionTrack source = info.Captions.Find(c => c.Translatable && !c.Auto) ?? info.Captions.Find(c => c.Translatable);
            return code != null && source != null ? new CaptionChoice { Track = source, TranslateTo = code } : null;
        }

        private void SetCaptions(CaptionChoice choice, bool announce)
        {
            captions = choice;
            cues = null;
            cueCursor = 0;
            lastCuePosMs = -1;
            captionShown = "";
            shownCue0 = null;
            shownCue1 = null;
            captionLabel?.Hide();
            int gen = ++captionGeneration;
            UpdateIndicators();
            if (choice == null)
            {
                captionTick?.Stop();
                if (announce)
                {
                    Toast(T("Subtitles off"));
                }
                return;
            }
            if (announce)
            {
                Toast(T("Subtitles: {0}", CaptionName(choice)));
            }
            UiGuard.Fire("PlayerScreen.LoadCues", () => LoadCues(choice, gen));
        }

        private async Task LoadCues(CaptionChoice choice, int gen)
        {
            List<CaptionCue> list = await YouTube.Captions(choice.Track.Url, choice.TranslateTo, Scope);
            if (closing || gen != captionGeneration)
            {
                return;
            }
            if ((list == null || list.Count == 0) && choice.TranslateTo.Length > 0)
            {
                // YouTube often refuses translations (HTTP 429): show the source track instead.
                list = await YouTube.Captions(choice.Track.Url, "", Scope);
                if (closing || gen != captionGeneration)
                {
                    return;
                }
                if (list != null && list.Count > 0)
                {
                    captions = new CaptionChoice { Track = choice.Track };
                    Toast(T("Translation unavailable: subtitles in {0}", choice.Track.Name));
                }
            }
            if (list == null || list.Count == 0)
            {
                Toast(T("Subtitles unavailable"));
                captions = null;
                captionTick?.Stop();
                UpdateIndicators();
                return;
            }
            cues = list;
            cueCursor = 0;
            lastCuePosMs = -1;
            captionTick?.Start();
        }

        private string CaptionName(CaptionChoice c)
        {
            if (c.TranslateTo.Length == 0)
            {
                return c.Track.Name;
            }
            return (info.Translations.TryGetValue(c.TranslateTo, out string name) && name.Length > 0 ? name : Languages.Name(c.TranslateTo))
                   + " " + T("(auto-translated)");
        }

        // The lines active at the playback position (speech-recognition tracks overlap: keep the last two).
        private void UpdateCaption()
        {
            if (closing)
            {
                return;
            }
            PlayerHandle h = playerHandle;
            if (cues == null || h == null || !h.IsAlive || ended)
            {
                if (captionLabel != null && captionLabel.Visibility)
                {
                    captionLabel.Hide();
                    captionShown = "";
                    shownCue0 = null;
                    shownCue1 = null;
                }
                return;
            }
            NativeCore.PlayerStats now = default;
            if (!h.TryGetStats(out now))
            {
                return;
            }
            long pos = now.PositionMs;
            if (pos < lastCuePosMs)
            {
                cueCursor = 0;
            }
            lastCuePosMs = pos;
            while (cueCursor < cues.Count && cues[cueCursor].EndMs <= pos)
            {
                cueCursor++;
            }
            CaptionCue active0 = null, active1 = null;
            for (int i = cueCursor; i < cues.Count; i++)
            {
                CaptionCue c = cues[i];
                if (c.StartMs > pos)
                {
                    break;
                }
                if (pos < c.EndMs)
                {
                    if (active0 == null)
                    {
                        active0 = c;
                    }
                    else if (active1 == null)
                    {
                        active1 = c;
                    }
                    else
                    {
                        active0 = active1;
                        active1 = c;
                    }
                }
            }
            if (active0 != shownCue0 || active1 != shownCue1)
            {
                shownCue0 = active0;
                shownCue1 = active1;
                string raw = active0 == null ? "" : active1 == null ? active0.Text : active0.Text + "\n" + active1.Text;
                string text = raw.Length == 0 ? "" : Widgets.Wrap(raw, 46);
                if (text != captionShown)
                {
                    captionShown = text;
                    if (text.Length == 0)
                    {
                        captionLabel?.Hide();
                    }
                    else
                    {
                        EnsureCaptionLabel();
                        // One space of padding on each line, inside the background.
                        captionLabel.Text = " " + text.Replace("\n", " \n ") + " ";
                        captionLabel.Show();
                    }
                }
            }
            if (captionLabel != null)
            {
                float targetY = chrome.Visibility && focus != Focus.Hidden && focus != Focus.Playlist && focus != Focus.Suggestions
                    ? CaptionBottomChrome : CaptionBottomFree;
                if (lastCaptionY != targetY)
                {
                    lastCaptionY = targetY;
                    captionLabel.PositionY = targetY;
                }
            }
        }

        private void ApplyCaptionStyle()
        {
            if (captionLabel == null)
            {
                return;
            }
            PlayerOptions p = App.Config.Player;
            float alpha = PlayerOptions.CaptionBackgrounds[p.CaptionBackground];
            captionLabel.PixelSize = PlayerOptions.CaptionSizes[p.CaptionSize];
            captionLabel.BackgroundColor = new Color(0.03f, 0.03f, 0.03f, alpha);
            StyleCaption(captionLabel, alpha);
        }

        // Without a background the text needs an outline to stay readable on bright pictures.
        public static void StyleCaption(TextLabel label, float backgroundAlpha)
        {
            using (var outline = new PropertyMap())
            using (var color = new PropertyValue(Color.Black))
            using (var width = new PropertyValue(backgroundAlpha < 0.3f ? 3f : 0f))
            {
                outline.Add("color", color);
                outline.Add("width", width);
                label.Outline = outline;
            }
        }

        // ---------------------------------------------------------------- SponsorBlock

        // Auto-skips, or offers (skip button) the segment under the playback position.
        private void CheckSegments(DateTime now)
        {
            if (segments.Count == 0 || live || stats.State != 3 || pendingSeekMs >= 0 ||
                System.Threading.Volatile.Read(ref seekingInFlight) > 0 || now < noSkipUntil)
            {
                return;
            }
            long pos = stats.PositionMs;
            // Small speed-scaled lookahead catches auto-skip boundaries despite the 250 ms playback tick.
            long autoLeadMs = (long)Math.Round(150.0 * Math.Max(1.0, sessionSpeed));
            SkipSegment autoMatch = null;
            SkipSegment manualMatch = null;
            foreach (SkipSegment s in segments)
            {
                if (pos >= s.EndMs - 300)
                {
                    s.Done |= pos >= s.EndMs;
                    continue;
                }
                if (s.Done)
                {
                    continue;
                }
                SkipMode mode = App.Config.ModeFor(s.Category);
                if (mode == SkipMode.Auto)
                {
                    long triggerMs = s.StartMs > 0 ? Math.Max(0, s.StartMs - autoLeadMs) : 0;
                    if (pos >= triggerMs && autoMatch == null)
                    {
                        autoMatch = s;
                    }
                }
                else if (mode == SkipMode.Manual && pos >= s.StartMs && manualMatch == null)
                {
                    manualMatch = s;
                }
            }
            SkipSegment current = autoMatch ?? manualMatch;
            if (current == null)
            {
                if (offered != null)
                {
                    offered = null;
                    if (skipButton != null)
                    {
                        skipButton.Available = false;
                        LayoutRightButtons();
                        SyncSkipPill();
                        if (focus == Focus.Buttons && buttons[buttonIndex] == skipButton)
                        {
                            buttonIndex = buttons.IndexOf(playButton);
                            RefreshButtons();
                        }
                    }
                }
                return;
            }
            SponsorCategory cat = SponsorCategory.Find(current.Category);
            string label = cat != null ? T(cat.Label) : current.Category;
            if (autoMatch != null)
            {
                // Chain overlapping or back-to-back Auto segments into a single seek.
                long chainEnd = current.EndMs;
                bool extended = true;
                while (extended)
                {
                    extended = false;
                    foreach (SkipSegment other in segments)
                    {
                        if (other.Done || App.Config.ModeFor(other.Category) != SkipMode.Auto)
                        {
                            continue;
                        }
                        if (other.EndMs >= current.StartMs && other.StartMs <= chainEnd + 500)
                        {
                            other.Done = true;
                            if (other.EndMs > chainEnd)
                            {
                                chainEnd = other.EndMs;
                                extended = true;
                            }
                        }
                    }
                }
                SkipTo(current, chainEnd);
                Toast(T("{0} skipped", label));
            }
            else if (offered != current && focus != Focus.Panel)
            {
                // Controls up: the focus jumps to "Skip"; otherwise the pill floats alone over the video.
                offered = current;
                EnsureSkipButton();
                skipButton.Label.Text = T("Skip: {0}", label);
                skipButton.Available = true;
                LayoutRightButtons();
                if (chrome.Visibility)
                {
                    ShowChrome(Focus.Buttons);
                    buttonIndex = buttons.IndexOf(skipButton);
                    RefreshButtons();
                }
                SyncSkipPill();
            }
        }

        // Without the controls, the skip pill sits alone over the video at its usual place (OK skips);
        // with them, it goes back among the buttons.
        private void SyncSkipPill()
        {
            if (skipButton == null)
            {
                return;
            }
            bool floating = offered != null && !chrome.Visibility && focus == Focus.Hidden;
            View pill = skipButton.View;
            View parent = floating ? Root : chrome;
            if (pill.GetParent() != parent)
            {
                pill.Unparent();
                parent.Add(pill);
            }
            if (floating)
            {
                pill.BackgroundColor = Theme.Accent;
                pill.Scale = Vector3.One;
            }
        }

        private void SkipTo(SkipSegment s, long targetEndMs = -1)
        {
            s.Done = true;
            offered = null;
            if (skipButton != null)
            {
                skipButton.Available = false;
                LayoutRightButtons();
                SyncSkipPill();
            }
            noSkipUntil = DateTime.Now.AddSeconds(1.5);
            long endMs = targetEndMs >= 0 ? targetEndMs : s.EndMs;
            long target = stats.DurationMs > 1000
                ? Math.Min(endMs, stats.DurationMs - 1000)
                : Math.Max(0, endMs);
            Seek(target);
        }

        private void ClearMarks()
        {
            foreach (View m in markViews)
            {
                track.Remove(m);
                m.Dispose();
            }
            markViews.Clear();
            marksDrawn = false;
        }

        // Coloured marks for the SponsorBlock segments on the seek bar.
        private void DrawMarks()
        {
            if (marksDrawn || stats.DurationMs <= 0 || segments.Count == 0)
            {
                return;
            }
            marksDrawn = true;
            foreach (SkipSegment s in segments)
            {
                long start = Math.Max(0, Math.Min(s.StartMs, stats.DurationMs));
                long end = Math.Max(0, Math.Min(s.EndMs, stats.DurationMs));
                if (end <= start)
                {
                    continue;
                }
                SponsorCategory cat = SponsorCategory.Find(s.Category);
                float x = (float)(ProgressWidth * start / (double)stats.DurationMs);
                float w = Math.Max(4f, (float)(ProgressWidth * (end - start) / (double)stats.DurationMs));
                if (x + w > ProgressWidth)
                {
                    w = Math.Max(1f, ProgressWidth - x);
                }
                var mark = new View { BackgroundColor = cat?.Color ?? Theme.Text, Position = new Position(x, 0), Size = new Size(w, track.SizeHeight) };
                track.Add(mark);
                markViews.Add(mark);
            }
            RaiseTrackLayers();
        }

        private void RaiseTrackLayers()
        {
            progressFill.RaiseToTop();
            chapterHighlight?.RaiseToTop();
            foreach (View t in chapterTickViews)
            {
                t.RaiseToTop();
            }
        }

        private void RefreshChapters()
        {
            if (live)
            {
                chapters.Clear();
                chaptersFromDetails = false;
                ExitChapterSeekMode();
                ClearChapterMarks();
                chaptersButton.Available = false;
                LayoutRightButtons();
                return;
            }
            long dur = stats.DurationMs > 0 ? stats.DurationMs : ParseDuration(item.Duration);
            List<VideoChapter> next;
            if (details != null && details.Chapters.Count > 0)
            {
                chaptersFromDetails = true;
                next = new List<VideoChapter>(details.Chapters.Count);
                foreach (VideoChapter c in details.Chapters)
                {
                    if (c.StartMs >= 0 && (dur <= 0 || c.StartMs < dur))
                    {
                        next.Add(c);
                    }
                }
            }
            else
            {
                chaptersFromDetails = false;
                next = YouTube.ParseDescriptionChapters(info.Description, dur);
            }
            chapters = next;
            ClearChapterMarks();
            chaptersButton.Available = chapters.Count > 0 && !live;
            LayoutRightButtons();
            if (focus == Focus.Buttons)
            {
                RefreshButtons();
            }
            if (chapterSeekMode)
            {
                if (chapters.Count == 0)
                {
                    ExitChapterSeekMode();
                }
                else
                {
                    chapterSeekIndex = Math.Clamp(chapterSeekIndex, 0, chapters.Count - 1);
                    UpdateChapterSeekUi();
                }
            }
        }

        private void ClearChapterMarks()
        {
            foreach (View v in chapterTickViews)
            {
                track.Remove(v);
                v.Dispose();
            }
            chapterTickViews.Clear();
            chapterMarksDrawn = false;
        }

        private void DrawChapterMarks()
        {
            if (chapterMarksDrawn || live || stats.DurationMs <= 0 || chapters.Count == 0)
            {
                return;
            }
            for (int i = chapters.Count - 1; i >= 0; i--)
            {
                if (chapters[i].StartMs >= stats.DurationMs)
                {
                    chapters.RemoveAt(i);
                }
            }
            if (!chaptersFromDetails && chapters.Count < 2)
            {
                chapters.Clear();
            }
            if (chapters.Count == 0)
            {
                chaptersButton.Available = false;
                LayoutRightButtons();
                ExitChapterSeekMode();
                return;
            }
            chapterMarksDrawn = true;
            float lastX = -10f;
            int h = (int)track.SizeHeight;
            foreach (VideoChapter c in chapters)
            {
                if (c.StartMs <= 0)
                {
                    continue;
                }
                float x = (float)(ProgressWidth * (c.StartMs / (double)stats.DurationMs)) - 1.5f;
                x = Math.Clamp(x, 1f, ProgressWidth - 4f);
                if (x - lastX < 4f)
                {
                    continue;
                }
                lastX = x;
                var tickView = new View { BackgroundColor = ChapterTickColor, Position = new Position(x, 0), Size = new Size(3, h) };
                track.Add(tickView);
                chapterTickViews.Add(tickView);
            }
            RaiseTrackLayers();
        }

        internal static int FindChapterIndex(IReadOnlyList<VideoChapter> list, long posMs)
        {
            if (list == null || list.Count == 0)
            {
                return 0;
            }
            int idx = 0;
            for (int i = 0; i < list.Count; i++)
            {
                if (list[i].StartMs <= posMs)
                {
                    idx = i;
                }
                else
                {
                    break;
                }
            }
            return idx;
        }

        private void EnterChapterSeekMode()
        {
            if (chapters.Count == 0 || live || stats.DurationMs <= 0)
            {
                return;
            }
            chapterSeekMode = true;
            long pos = seekingTargetMs >= 0 ? seekingTargetMs : stats.PositionMs;
            chapterSeekIndex = FindChapterIndex(chapters, pos);
            lastChapterInfoText = null;
            UpdateChapterSeekUi();
        }

        private void ExitChapterSeekMode()
        {
            if (!chapterSeekMode)
            {
                return;
            }
            chapterSeekMode = false;
            lastChapterInfoText = null;
            track.BackgroundColor = TrackIdleColor;
            progressFill.BackgroundColor = Theme.Accent;
            playhead.BackgroundColor = Theme.Accent;
            chapterHighlight?.Hide();
            chapterInfoPill?.Hide();
            chipsHost.Show();
        }

        private void UpdateChapterSeekUi()
        {
            if (!chapterSeekMode || chapters.Count == 0)
            {
                return;
            }
            EnsureChapterSeekUi();
            chapterSeekIndex = Math.Clamp(chapterSeekIndex, 0, chapters.Count - 1);
            VideoChapter ch = chapters[chapterSeekIndex];
            long dur = Math.Max(stats.DurationMs, 1);
            long endMs = chapterSeekIndex + 1 < chapters.Count ? Math.Min(dur, chapters[chapterSeekIndex + 1].StartMs) : dur;
            float startX = (float)(ProgressWidth * Math.Min(1.0, ch.StartMs / (double)dur));
            float endX = (float)(ProgressWidth * Math.Min(1.0, endMs / (double)dur));
            float segW = Math.Max(6f, endX - startX);

            track.BackgroundColor = ChapterTrackBlue;
            progressFill.BackgroundColor = ChapterFillBlue;
            playhead.BackgroundColor = ChapterBlue;
            chapterHighlight.PositionX = startX;
            chapterHighlight.SizeWidth = segW;
            chapterHighlight.SizeHeight = track.SizeHeight;
            chapterHighlight.Show();
            RaiseTrackLayers();

            playhead.PositionX = ProgressX + startX - 5;
            chipsHost.Hide();

            string infoText = $"{Format(ch.StartMs)}  •  {ch.Title}";
            if (lastChapterInfoText != infoText)
            {
                lastChapterInfoText = infoText;
                chapterInfoLabel.Text = infoText;
            }
            float estW = Widgets.EstimateTextWidth(infoText, Theme.SmallSize - 1) + 40f;
            float pillW = Math.Clamp(estW, 180f, 920f);
            chapterInfoPill.SizeWidth = pillW;
            chapterInfoLabel.SizeWidth = pillW - 28f;
            float centerX = ProgressX + startX + segW * 0.5f;
            float pillX = Math.Clamp(centerX - pillW * 0.5f, ProgressX, ProgressX + ProgressWidth - pillW);
            chapterInfoPill.PositionX = pillX;
            chapterInfoPill.Show();
            chapterInfoPill.RaiseToTop();
            UpdateStoryboardPreview(ch.StartMs);
        }

        // ---------------------------------------------------------------- chrome & focus

        private void ShowChrome(Focus target)
        {
            EnsureChrome();
            HideActionHud();
            bool wasHidden = !chrome.Visibility;
            if (wasHidden)
            {
                chromeFade = Widgets.FadeIn(chrome, chromeFade, 175);
            }
            else
            {
                chromeFade?.Stop();
                chrome.Opacity = 1f;
            }
            SyncChannelMarquee(true);
            if (!loadingShown)
            {
                SetTickInterval(250);
            }
            SyncSkipPill();
            chromeUntil = DateTime.Now.AddSeconds(App.Config.Player.OsdTimeoutSeconds);
            if (target != Focus.Hidden)
            {
                focus = target;
            }
            float lift = focus == Focus.Playlist ? -ChromeLift
                       : focus == Focus.Suggestions ? -(ChromeLift + (InList ? Theme.RowHeight : 0))
                       : 0;
            if (wasHidden)
            {
                chrome.PositionY = lift + 16;
            }
            slide = Widgets.Slide(chrome, 0, lift, slide, wasHidden ? 195 : 220);
            RefreshButtons();
            bool showRows = focus == Focus.Playlist || focus == Focus.Suggestions;
            if (showRows)
            {
                playlistRow?.SetShown(true);
                suggestions?.SetShown(true);
                playlistRow?.RequestWork?.Invoke();
                suggestions?.RequestWork?.Invoke();
            }
            playlistRow?.SetFocused(focus == Focus.Playlist);
            suggestions?.SetFocused(focus == Focus.Suggestions);
            // Focused seek bar: vertical M3E pill playhead and a thicker rounded track.
            RefreshChips();
            bool onTimeline = focus == Focus.Timeline;
            Widgets.SetVisible(playhead, onTimeline);
            playhead.Scale = onTimeline ? new Vector3(1.15f, 1.15f, 1f) : Vector3.One;
            track.SizeHeight = onTimeline ? 10 : 5;
            progressFill.SizeHeight = track.SizeHeight;
            Widgets.Round(track, track.SizeHeight / 2f);
            Widgets.Round(progressFill, track.SizeHeight / 2f);
            if (chapterHighlight != null)
            {
                chapterHighlight.SizeHeight = track.SizeHeight;
            }
            foreach (View m in markViews)
            {
                m.SizeHeight = track.SizeHeight;
            }
            foreach (View t in chapterTickViews)
            {
                t.SizeHeight = track.SizeHeight;
            }
            if ((!onTimeline || !chapterSeekMode) && pendingSeekMs < 0)
            {
                HideStoryboardPreview();
            }
            UpdateChrome(DateTime.Now);
        }

        private void HideChrome()
        {
            if (!chromeBuilt)
            {
                chrome.Hide();
                return;
            }
            ExitChapterSeekMode();
            focus = Focus.Hidden;
            if (pendingSeekMs < 0)
            {
                HideStoryboardPreview();
            }
            chromeFade?.Stop();
            chrome.Opacity = 1f;
            chrome.Hide();
            SyncChannelMarquee(false);
            chrome.PositionY = 0;
            tooltip?.Hide();
            playlistRow?.SetFocused(false);
            suggestions?.SetFocused(false);
            playlistRow?.SetShown(false);
            suggestions?.SetShown(false);
            playlistRow?.UnloadAll();
            suggestions?.UnloadAll();
            SyncSkipPill();
        }

        private void RefreshButtons()
        {
            if (btnScaleAnim == null)
            {
                btnScaleAnim = new Animation(165);
            }
            else
            {
                btnScaleAnim.Stop();
                btnScaleAnim.Clear();
            }
            for (int i = 0; i < buttons.Count; i++)
            {
                bool f = focus == Focus.Buttons && i == buttonIndex;
                buttons[i].View.BackgroundColor = f ? Theme.Accent : M3Surface;
                Widgets.Round(buttons[i].View, f ? Theme.ButtonSquircleRadius : ButtonSize / 2f);
                btnScaleAnim.AnimateTo(buttons[i].View, "Scale", f ? new Vector3(1.12f, 1.12f, 1f) : Vector3.One, Widgets.ExpressiveSpring);
            }
            if (buttons.Count > 0)
            {
                btnScaleAnim.Play();
            }
            UpdateTooltip();
        }

        private void UpdateIndicators()
        {
            foreach (Button b in buttons)
            {
                if (b.Indicator == null)
                {
                    continue;   // the skip pill
                }
                bool on = b.Action == Action.Captions ? captions != null
                        : b.Action == Action.Autoplay ? autoplay
                        : b.Action == Action.Loop ? Loop
                        : b.Action == Action.Stats && statsVisible;
                        // Legacy NUI Stats for Nerds:
                        // : b.Action == Action.Stats && statsLabel != null && statsLabel.Visibility;
                Widgets.SetVisible(b.Indicator, on && b.Available);
            }
            if (autoplayKnob != null)
            {
                autoplayKnob.PositionX = autoplay ? 14 : 4;
            }
        }

        // Name (and state) of the focused button, above it.
        private void UpdateTooltip()
        {
            if (focus != Focus.Buttons || buttonIndex >= buttons.Count || (skipButton != null && buttons[buttonIndex] == skipButton))
            {
                tooltip?.Hide();
                return;
            }
            Button b = buttons[buttonIndex];
            string text = b.Action switch
            {
                Action.Restart => T("Restart"),
                Action.PlayPause => stats.State == 4 || ended ? T("Play") : T("Pause"),
                Action.Next => InList ? T("Next in the list") : T("Next video"),
                Action.Comments => T("Comments"),
                Action.Description => T("Description"),
                Action.Chapters => T("Chapters"),
                Action.Autoplay => autoplay ? T("Autoplay: on") : T("Autoplay: off"),
                Action.Captions => T("Subtitles: {0}", captions != null ? CaptionName(captions) : T("off")),
                Action.Audio => T("Audio track: {0}", AudioName(info.AudioTrack)),
                Action.Speed => T("Speed: {0}", SpeedLabel(sessionSpeed)),
                Action.Quality => T("Quality: {0}", info.Current != null ? QualityLabel(info.Current) : maxHeight + "p"),
                Action.Loop => Loop ? T("Loop: on") : T("Loop: off"),
                Action.Stats => T("Stats for nerds"),
                _ => "",
            };
            EnsureTooltip();
            if (lastTooltipText != text)
            {
                lastTooltipText = text;
                tooltip.Text = "  " + text + "  ";
            }
            // Centred below the button, kept on screen; glides horizontally between buttons.
            float center = b.View.PositionX + b.View.SizeWidth / 2;
            float half = Math.Min(400, text.Length * 6.0f + 26);
            float targetX = Math.Max(ProgressX + half, Math.Min(ProgressX + ProgressWidth - half, center));
            float targetY = ButtonsY + ButtonSize + 10;
            if (tooltip.Visibility)
            {
                if (float.IsNaN(lastTooltipTargetX) || Math.Abs(targetX - lastTooltipTargetX) >= 0.5f)
                {
                    lastTooltipTargetX = targetX;
                    tooltip.PositionY = targetY;
                    tooltipAnim = Widgets.SlideX(tooltip, targetX, tooltipAnim, 160, Widgets.ExpressiveSpring);
                }
            }
            else
            {
                tooltipAnim?.Stop();
                tooltip.PositionX = targetX;
                tooltip.PositionY = targetY;
                lastTooltipTargetX = targetX;
                tooltip.Show();
            }
        }

        // Next / previous visible button in screen order.
        private void PreloadNext(VideoItem next)
        {
            if (next == null || string.IsNullOrEmpty(next.Id) || preloadedVideoId == next.Id)
            {
                return;
            }
            preloadedVideoId = next.Id;
            string nextId = next.Id;
            Task.Run(() => NativeCore.YtPreload(nextId));
        }

        private void MoveButton(int delta)
        {
            if (visibleOrder.Count == 0)
            {
                return;
            }
            int at = visibleOrder.IndexOf(buttonIndex);
            at = Math.Max(0, Math.Min(visibleOrder.Count - 1, (at < 0 ? 0 : at) + delta));
            buttonIndex = visibleOrder[at];
            RefreshButtons();
        }

        public override bool OnKey(string key)
        {
            bool back = key == "XF86Back" || key == "Escape";
            if (fatalError)
            {
                return !back;
            }
            EnsureChrome();
            if (key.StartsWith("XF86AudioRaise") || key.StartsWith("XF86AudioLower") || key.StartsWith("XF86AudioMute"))
            {
                return true;   // volume: the TV handles it, the controls stay as they are
            }
            if (key == "XF86AudioStop")
            {
                return false;  // pop the player screen
            }
            // Remote media transport keys work whatever has the focus (unless typing a comment).
            if (commentsPanel == null || !commentsPanel.EntryOpen)
            {
                if (key == "XF86PlayBack" || key == "XF86AudioPlay" || key == "XF86AudioPause")
                {
                    if (ended && (key == "XF86PlayBack" || key == "XF86AudioPlay"))
                    {
                        App.Replace(new PlayerScreen(App, item, 0, maxHeight));
                        return true;
                    }
                    bool shouldToggle = key == "XF86PlayBack"
                        || (key == "XF86AudioPlay" && stats.State == 4)
                        || (key == "XF86AudioPause" && stats.State == 3);
                    if (shouldToggle)
                    {
                        bool willPause = stats.State == 3;
                        TogglePause();
                        if (focus == Focus.Hidden)
                        {
                            ShowActionHud(willPause ? "⏸  " + T("Paused") : "▶  " + T("Playing"));
                        }
                    }
                    if (focus != Focus.Hidden && focus != Focus.Panel && focus != Focus.UpNext && focus != Focus.Comments)
                    {
                        ShowChrome(Focus.Hidden);
                    }
                    return true;
                }
                if (key == "XF86AudioNext")
                {
                    Activate(Action.Next);
                    return true;
                }
                if (key == "XF86AudioPrev")
                {
                    Activate(Action.Restart);
                    return true;
                }
                if (key == "XF86AudioRewind" || key == "XF86AudioForward")
                {
                    if (focus != Focus.Panel && focus != Focus.UpNext && focus != Focus.Comments)
                    {
                        ExitChapterSeekMode();
                        int dir = key == "XF86AudioRewind" ? -1 : 1;
                        BeginSeekKey(dir);
                    }
                    return true;
                }
            }
            switch (focus)
            {
                case Focus.Hidden:
                    if (back)
                    {
                        return false;
                    }
                    if (key == "Return" && offered != null)
                    {
                        Activate(Action.Skip);
                    }
                    else if (key == "Return")
                    {
                        bool willPause = stats.State == 3;
                        TogglePause();
                        ShowActionHud(willPause ? "⏸  " + T("Paused") : "▶  " + T("Playing"));
                    }
                    else if ((key == "Left" || key == "Right") && !live)
                    {
                        BeginSeekKey(key == "Left" ? -1 : 1);
                    }
                    else if (key == "Down")
                    {
                        Focus target = playlistRow != null && playlistRow.Count > 0 ? Focus.Playlist
                                     : suggestions != null && suggestions.Count > 0 ? Focus.Suggestions
                                     : Focus.Buttons;
                        if (target == Focus.Buttons)
                        {
                            buttonIndex = buttons.IndexOf(playButton);
                        }
                        ShowChrome(target);
                    }
                    else
                    {
                        buttonIndex = buttons.IndexOf(offered != null && skipButton != null ? skipButton : playButton);
                        ShowChrome(Focus.Buttons);
                    }
                    return true;

                case Focus.Timeline:
                    if (chapterSeekMode)
                    {
                        switch (key)
                        {
                            case "Left":
                                if (chapterSeekIndex > 0)
                                {
                                    chapterSeekIndex--;
                                    UpdateChapterSeekUi();
                                }
                                break;
                            case "Right":
                                if (chapterSeekIndex < chapters.Count - 1)
                                {
                                    chapterSeekIndex++;
                                    UpdateChapterSeekUi();
                                }
                                break;
                            case "Return":
                                if (chapterSeekIndex >= 0 && chapterSeekIndex < chapters.Count)
                                {
                                    long targetMs = chapters[chapterSeekIndex].StartMs;
                                    ExitChapterSeekMode();
                                    SeekToChapter(targetMs);
                                    if (closing)
                                    {
                                        return true;
                                    }
                                }
                                else
                                {
                                    ExitChapterSeekMode();
                                }
                                break;
                            case "Down":
                                ExitChapterSeekMode();
                                buttonIndex = buttons.IndexOf(playButton);
                                focus = Focus.Buttons;
                                break;
                            case "Up":
                                ExitChapterSeekMode();
                                focus = Focus.Actions;
                                break;
                            case "XF86Back":
                            case "Escape":
                                ExitChapterSeekMode();
                                ShowChrome(Focus.Timeline);
                                return true;
                        }
                        ShowChrome(Focus.Hidden);
                        return true;
                    }
                    switch (key)
                    {
                        case "Left":
                        case "Right":
                            BeginSeekKey(key == "Left" ? -1 : 1);
                            break;
                        case "Return":
                            if (pendingSeekMs >= 0)
                            {
                                CommitSeek();
                            }
                            else if (chapters.Count > 0 && !live && stats.DurationMs > 0)
                            {
                                EnterChapterSeekMode();
                            }
                            else
                            {
                                TogglePause();
                            }
                            break;
                        case "Down":
                            buttonIndex = buttons.IndexOf(playButton);
                            focus = Focus.Buttons;
                            break;
                        case "Up":
                            focus = Focus.Actions;
                            break;
                        case "XF86Back":
                        case "Escape":
                            HideChrome();
                            return true;
                    }
                    ShowChrome(Focus.Hidden);
                    return true;

                case Focus.Actions:
                    switch (key)
                    {
                        case "Left":
                            MoveChip(-1);
                            break;
                        case "Right":
                            MoveChip(1);
                            break;
                        case "Return":
                            ActivateChip(chips[chipIndex]);
                            if (closing || focus != Focus.Actions)
                            {
                                return true;
                            }
                            break;
                        case "Down":
                            if (live)
                            {
                                buttonIndex = buttons.IndexOf(playButton);
                                focus = Focus.Buttons;
                            }
                            else
                            {
                                focus = Focus.Timeline;
                            }
                            break;
                        case "Up":
                        case "XF86Back":
                        case "Escape":
                            HideChrome();
                            return true;
                    }
                    ShowChrome(Focus.Hidden);
                    return true;

                case Focus.Buttons:
                    switch (key)
                    {
                        case "Left":
                            MoveButton(-1);
                            break;
                        case "Right":
                            MoveButton(1);
                            break;
                        case "Return":
                            Activate(buttons[buttonIndex].Action);
                            if (closing || focus != Focus.Buttons)
                            {
                                return true;   // replaced by another video, or a panel took the focus
                            }
                            break;
                        case "Down":
                            if (playlistRow != null && playlistRow.Count > 0)
                            {
                                focus = Focus.Playlist;
                            }
                            else if (suggestions != null && suggestions.Count > 0)
                            {
                                focus = Focus.Suggestions;
                            }
                            break;
                        case "Up":
                            focus = live ? Focus.Actions : Focus.Timeline;
                            break;
                        case "XF86Back":
                        case "Escape":
                            if (ended)
                            {
                                return false;
                            }
                            HideChrome();
                            return true;
                    }
                    ShowChrome(Focus.Hidden);
                    return true;

                case Focus.Playlist:
                    switch (key)
                    {
                        case "Left":
                            playlistRow.Move(-1);
                            break;
                        case "Right":
                            playlistRow.Move(1);
                            break;
                        case "Return":
                            if (playlistRow.FocusedItem != null)
                            {
                                App.Replace(new PlayerScreen(App, playlistRow.FocusedItem));
                            }
                            return true;
                        case "Down":
                            if (suggestions != null && suggestions.Count > 0)
                            {
                                focus = Focus.Suggestions;
                            }
                            break;
                        case "Up":
                        case "XF86Back":
                        case "Escape":
                            focus = Focus.Buttons;
                            break;
                    }
                    ShowChrome(Focus.Hidden);
                    return true;

                case Focus.Suggestions:
                    switch (key)
                    {
                        case "Left":
                            suggestions.Move(-1);
                            break;
                        case "Right":
                            suggestions.Move(1);
                            break;
                        case "Return":
                            if (suggestions.FocusedItem != null)
                            {
                                App.Replace(new PlayerScreen(App, suggestions.FocusedItem));
                            }
                            return true;
                        case "Up":
                            focus = playlistRow != null && playlistRow.Count > 0 ? Focus.Playlist : Focus.Buttons;
                            break;
                        case "XF86Back":
                        case "Escape":
                            focus = Focus.Buttons;
                            break;
                    }
                    ShowChrome(Focus.Hidden);
                    return true;

                case Focus.Panel:
                    PanelKey(key);
                    return true;
                case Focus.Comments:
                    if (commentsPanel == null || !commentsPanel.Key(key))
                    {
                        CloseCommentsSplit();
                    }
                    return true;

                case Focus.UpNext:
                    return UpNextKey(key);
            }
            return true;
        }

        private void Activate(Action action)
        {
            switch (action)
            {
                case Action.Restart:
                    if (ended)
                    {
                        App.Replace(new PlayerScreen(App, item, 0, maxHeight));   // the stream is over: replay it
                    }
                    else
                    {
                        Seek(0);
                    }
                    break;
                case Action.PlayPause:
                    if (ended)
                    {
                        App.Replace(new PlayerScreen(App, item, 0, maxHeight));
                    }
                    else
                    {
                        TogglePause();
                    }
                    break;
                case Action.Next:
                    if (InList && playlistRow?.FirstItem != null)
                    {
                        App.Replace(new PlayerScreen(App, playlistRow.FirstItem));
                    }
                    else if (suggestions != null && suggestions.Count > 0)
                    {
                        App.Replace(new PlayerScreen(App, suggestions.FocusedItem));
                    }
                    break;
                case Action.Comments:
                    OpenCommentsSplit();
                    break;
                case Action.Description:
                    OpenDescriptionSplit();
                    break;
                case Action.Chapters:
                    OpenChaptersSplit();
                    break;
                case Action.Skip:
                    if (offered != null)
                    {
                        SkipTo(offered);
                        buttonIndex = buttons.IndexOf(playButton);
                    }
                    break;
                case Action.Captions:
                case Action.Audio:
                case Action.Speed:
                case Action.Quality:
                    OpenPanel(action);
                    break;
                case Action.Autoplay:
                    autoplay = !autoplay;
                    Toast(autoplay ? T("Autoplay on") : T("Autoplay off"));
                    UpdateIndicators();
                    break;
                case Action.Loop:
                    loopVideoId = Loop ? null : item.Id;
                    Toast(Loop ? T("Loop on") : T("Loop off"));
                    UpdateIndicators();
                    break;
                case Action.Stats:
                    statsVisible = !statsVisible;
                    if (!statsVisible)
                    {
                        runtimeStatsTag = null;
                        tlsStatsTag = null;
                        NativeCore.HudHide();
                    }
                    // Legacy NUI Stats for Nerds:
                    // EnsureStatsLabel();
                    // bool showStats = !statsLabel.Visibility;
                    // Widgets.SetVisible(statsLabel, showStats);
                    // if (!showStats) { statsLabel.Text = ""; }
                    lastStatsUiAt = default;
                    UpdateIndicators();
                    break;
            }
        }

        // ---------------------------------------------------------------- option panels

        private void OpenChannelPicker(List<ChannelBadge> channels)
        {
            pickerChannels = channels;
            panelReturnFocus = Focus.Actions;
            var items = new List<ListPanel.Item>(channels.Count);
            foreach (ChannelBadge ch in channels)
            {
                items.Add(new ListPanel.Item
                {
                    Text = !string.IsNullOrEmpty(ch.Name) ? ch.Name : ch.Id,
                    SubText = !string.IsNullOrEmpty(ch.Subscribers) ? ch.Subscribers : null,
                    AvatarUrl = ch.Avatar ?? "",
                });
            }
            tooltip?.Hide();
            EnsurePanel();
            panel.Open(T("Channels"), items, ProgressX, ActionsY - 14, 580, alignLeft: true);
            focus = Focus.Panel;
        }

        private void OpenPanel(Action kind)
        {
            pickerChannels = null;
            panelReturnFocus = Focus.Buttons;
            panelKind = kind;
            var items = new List<ListPanel.Item>();
            string title = "";
            int width = 560;
            switch (kind)
            {
                case Action.Captions:
                    title = T("Subtitles");
                    width = 680;
                    items.Add(new ListPanel.Item { Text = T("Off"), Checked = captions == null });
                    foreach (CaptionTrack c in info.Captions)
                    {
                        items.Add(new ListPanel.Item
                        {
                            Text = c.Name,
                            Checked = captions != null && captions.Track == c && captions.TranslateTo.Length == 0,
                        });
                    }
                    CaptionChoice tr = PanelTranslation();
                    if (tr != null)
                    {
                        items.Add(new ListPanel.Item
                        {
                            Text = CaptionName(tr),
                            Detail = T("Translated from: {0}", tr.Track.Name),
                            Checked = captions != null && captions.TranslateTo == tr.TranslateTo,
                        });
                    }
                    break;
                case Action.Audio:
                    title = T("Audio track");
                    width = 480;
                    foreach (AudioTrack a in info.AudioTracks)
                    {
                        items.Add(new ListPanel.Item
                        {
                            Text = AudioName(a.Id),
                            SubText = a.Original ? T("Original track") : a.AutoDubbed ? T("Auto-dubbed") : a.Descriptive ? T("Audio description") : null,
                            Checked = a.Id == info.AudioTrack,
                        });
                    }
                    break;
                case Action.Speed:
                    title = T("Playback speed");
                    foreach (double s in Speeds)
                    {
                        items.Add(new ListPanel.Item { Text = SpeedLabel(s), Checked = s == sessionSpeed });
                    }
                    break;
                case Action.Quality:
                    title = T("Quality");
                    width = 480;
                    foreach (VideoQuality q in PanelQualities())
                    {
                        string res = q.Height == 2160 ? "2160p (4K)" : q.Height == 1440 ? "1440p (2K)" : $"{q.Height}p";
                        string codec = q.Codec == "avc1" ? "H.264" : q.Codec == "vp9" ? "VP9" : q.Codec == "av01" ? "AV1" : "";
                        string sub = q.Fps > 0 ? $"{q.Fps} fps" : "";
                        if (codec.Length > 0) sub = sub.Length > 0 ? $"{sub} · {codec}" : codec;
                        string hdr = q.Hdr ? (!string.IsNullOrEmpty(q.HdrMode) && q.HdrMode != "None" ? q.HdrMode : "HDR") : null;
                        items.Add(new ListPanel.Item
                        {
                            Text = res,
                            SubText = sub,
                            Badge = hdr,
                            Checked = q.Height == (info.Current != null ? info.Current.Height : maxHeight),
                        });
                    }
                    break;
            }
            if (items.Count == 0)
            {
                return;
            }
            tooltip?.Hide();
            EnsurePanel();
            panel.Open(title, items, ProgressX + ProgressWidth, ButtonsY - 20, width);
            focus = Focus.Panel;
        }

        // The machine-translated entry: to the preferred subtitle language, or the YouTube language, when the
        // video has no track in it.
        private CaptionChoice PanelTranslation()
        {
            string lang = App.Config.Player.CaptionLang.Length > 0 ? App.Config.Player.CaptionLang : App.Config.Language;
            if (info.Captions.Exists(c => Languages.Base(c.Lang) == lang))
            {
                return null;
            }
            return TranslationChoice(lang);
        }

        private void PanelKey(string key)
        {
            switch (key)
            {
                case "Up":
                    panel.Move(-1);
                    return;
                case "Down":
                    panel.Move(1);
                    return;
                case "Return":
                    PanelChoose(panel.Index);
                    if (!closing)
                    {
                        ClosePanel();
                    }
                    return;
                case "XF86Back":
                case "Escape":
                    ClosePanel();
                    return;
            }
        }

        private void PanelChoose(int i)
        {
            if (pickerChannels != null)
            {
                if (i >= 0 && i < pickerChannels.Count)
                {
                    ChannelBadge ch = pickerChannels[i];
                    pickerChannels = null;
                    panel?.Hide();
                    int subState = details != null && ch.Id == details.ChannelId ? details.Subscribed : -1;
                    App.Replace(new ChannelScreen(App, ch.Id, ch.Name, ch.Avatar, subState));
                }
                return;
            }
            PlayerOptions p = App.Config.Player;
            switch (panelKind)
            {
                case Action.Captions:
                    if (i == 0)
                    {
                        SetCaptions(null, true);
                        p.CaptionLang = "";
                    }
                    else if (i <= info.Captions.Count)
                    {
                        CaptionTrack c = info.Captions[i - 1];
                        SetCaptions(new CaptionChoice { Track = c }, true);
                        p.CaptionLang = Languages.Base(c.Lang);
                    }
                    else
                    {
                        CaptionChoice tr = PanelTranslation();
                        if (tr != null)
                        {
                            SetCaptions(tr, true);
                            p.CaptionLang = Languages.Base(tr.TranslateTo);
                        }
                    }
                    App.Config.Save();   // the choice becomes the default for the next videos
                    break;
                case Action.Audio:
                    AudioTrack a = info.AudioTracks[i];
                    if (a.Id != info.AudioTrack)
                    {
                        audioTrack = a.Id;
                        Toast(T("Audio track: {0}", AudioName(a.Id)));
                        Restart();
                    }
                    break;
                case Action.Speed:
                    sessionSpeed = Speeds[i];
                    int rateRc = 0;
                    PlayerHandle speedHandle = playerHandle;
                    if (speedHandle != null)
                    {
                        rateRc = speedHandle.TryUse(p => NativeCore.PlayerSetRate(p, sessionSpeed));
                    }
                    if (rateRc != 0 && sessionSpeed != 1.0)
                    {
                        Toast(T("Speed not supported right now"));
                    }
                    else
                    {
                        Toast(sessionSpeed == 1.0 ? T("Normal speed") : T("Speed {0}", SpeedLabel(sessionSpeed)));
                    }
                    break;
                case Action.Quality:
                    VideoQuality q = PanelQualities()[i];
                    if (info.Current == null || q.Height != info.Current.Height)
                    {
                        Toast(T("Quality {0}", QualityLabel(q)));
                        maxHeight = q.Height;
                        Restart();
                    }
                    break;
            }
        }

        private void ClosePanel()
        {
            pickerChannels = null;
            panel?.CloseAnimated();
            focus = panelReturnFocus;
            ShowChrome(Focus.Hidden);
        }

        // Approximate width for centering and single-line clipping: NUI does not compute NaturalSize.Height
        // synchronously for wrapped text.

        // ---------------------------------------------------------------- up next

        private void ShowUpNext(VideoItem next)
        {
            upNextItem = next;
            if (upNext == null)
            {
                upNext = Widgets.Rounded(new Color(0.07f, 0.07f, 0.07f, 0.95f), 1180, 400, Theme.PanelRadius + 4);
                upNext.Position = new Position(370, 300);
                Root.Add(upNext);
            }
            foreach (View v in new List<View>(upNext.Children))
            {
                upNext.Remove(v);
                v.Dispose();
            }
            var thumb = Widgets.Round(new ImageView { Size = new Size(480, 270), Position = new Position(40, 40),
                                                      BackgroundColor = Theme.Surface, ResourceUrl = next.Thumbnail }, 14);
            upNext.Add(thumb);
            var heading = Widgets.Label(T("Up next"), Theme.BodySize, Theme.Accent, 600);
            heading.Position = new Position(560, 44);
            upNext.Add(heading);
            var title = Widgets.Label(next.Title, Theme.TitleSize, Theme.Text, 580, 100);
            title.MultiLine = true;
            title.Position = new Position(560, 84);
            upNext.Add(title);
            var channel = Widgets.Label(next.Channel, Theme.BodySize, Theme.TextDim, 580);
            channel.Position = new Position(560, 196);
            upNext.Add(channel);
            upNextCountdown = Widgets.Label("", Theme.BodySize, Theme.Text, 580);
            upNextCountdown.Position = new Position(560, 250);
            upNext.Add(upNextCountdown);
            upNextPlay = new Widgets.PillButton(T("Play now"), "play", 330);
            upNextPlay.Position = new Position(560, 296);
            upNext.Add(upNextPlay);
            upNextCancel = new Widgets.PillButton(T("Cancel"), null, 220);
            upNextCancel.Position = new Position(910, 296);
            upNext.Add(upNextCancel);
            upNextFocus = 0;
            upNextPlay.SetFocused(true);
            upNextAt = DateTime.Now.AddSeconds(UpNextSeconds);
            upNextCountdown.Text = T("Playing in {0} s", UpNextSeconds);
            PreloadNext(next);
            HideChrome();
            panel?.Hide();
            upNext.Show();
            focus = Focus.UpNext;
        }

        private bool UpNextKey(string key)
        {
            switch (key)
            {
                case "Left":
                case "Right":
                    upNextFocus = key == "Left" ? 0 : 1;
                    upNextPlay.SetFocused(upNextFocus == 0);
                    upNextCancel.SetFocused(upNextFocus == 1);
                    return true;
                case "Return":
                    if (upNextFocus == 0)
                    {
                        App.Replace(new PlayerScreen(App, upNextItem));
                    }
                    else
                    {
                        CancelUpNext();
                    }
                    return true;
                case "XF86Back":
                case "Escape":
                    CancelUpNext();
                    return true;
            }
            return true;
        }

        // Stays on the finished video with the controls (replay, suggestions); Retour leaves.
        private void CancelUpNext()
        {
            upNext.Hide();
            buttonIndex = buttons.IndexOf(playButton);
            ShowChrome(Focus.Buttons);
        }

        // ---------------------------------------------------------------- playback helpers

        private void TogglePause()
        {
            playerHandle?.TryUse(NativeCore.PlayerTogglePause);
        }

        public override void OnKeyUp(string key)
        {
            bool isSeekKey = key == "Left" || key == "Right" || key == "XF86AudioRewind" || key == "XF86AudioForward";
            if (!isSeekKey || heldSeekDir == 0)
            {
                return;
            }
            bool wasLongPress = longPressSeeking;
            StopHoldSeek();
            if (pendingSeekMs >= 0)
            {
                if (wasLongPress)
                {
                    CommitSeek();
                }
                else
                {
                    ScheduleTapSeekCommit();
                }
            }
        }

        private void ScheduleTapSeekCommit()
        {
            StopTapSeekTimer();
            if (closing || IsDisposed || pendingSeekMs < 0)
            {
                return;
            }
            double elapsedMs = (DateTime.Now - pendingSeekAt).TotalMilliseconds;
            uint delayMs = (uint)Math.Max(40, (int)Math.Round(TapSeekCommitMs - elapsedMs));
            tapSeekTimer = new Timer(delayMs);
            tapSeekTimer.Tick += (s, e) =>
            {
                UiGuard.Run("PlayerScreen.TapSeekCommit", () =>
                {
                    StopTapSeekTimer();
                    if (!closing && !IsDisposed && pendingSeekMs >= 0 && !longPressSeeking && heldSeekDir == 0)
                    {
                        CommitSeek();
                    }
                });
                return false;
            };
            tapSeekTimer.Start();
        }

        private void StopTapSeekTimer()
        {
            if (tapSeekTimer != null)
            {
                tapSeekTimer.Stop();
                tapSeekTimer.Dispose();
                tapSeekTimer = null;
            }
        }

        private void BeginSeekKey(int direction)
        {
            StopTapSeekTimer();
            if (live || ended || stats.DurationMs <= 0)
            {
                SeekBy(direction);
                return;
            }
            if (heldSeekDir != direction)
            {
                StopHoldSeek();
                heldSeekDir = direction;
                longPressSeeking = false;
                if (holdSeekTimer == null)
                {
                    holdSeekTimer = new Timer(120);
                    holdSeekTimer.Tick += (s, e) =>
                    {
                        UiGuard.Run("PlayerScreen.HoldSeek", () =>
                        {
                            if (closing || IsDisposed || heldSeekDir == 0)
                            {
                                StopHoldSeek();
                                return;
                            }
                            DateTime now = DateTime.Now;
                            if ((now - seekStartAt).TotalMilliseconds >= 350 &&
                                (now - pendingSeekAt).TotalMilliseconds >= 130)
                            {
                                longPressSeeking = true;
                                SeekBy(heldSeekDir);
                            }
                        });
                        return heldSeekDir != 0;
                    };
                }
                holdSeekTimer.Start();
            }
            else if ((DateTime.Now - seekStartAt).TotalMilliseconds >= 350)
            {
                longPressSeeking = true;
            }
            SeekBy(direction);
        }

        private void StopHoldSeek()
        {
            heldSeekDir = 0;
            longPressSeeking = false;
            if (holdSeekTimer != null)
            {
                holdSeekTimer.Stop();
                holdSeekTimer.Dispose();
                holdSeekTimer = null;
            }
        }

        // Repeated presses or long-press holds accumulate; the seek is issued on release or after a short pause.
        private void SeekBy(int direction)
        {
            if (live)
            {
                Toast(T("Live: no seeking"));
                return;
            }
            if (ended || stats.DurationMs <= 0)
            {
                return;
            }
            DateTime now = DateTime.Now;
            if (pendingSeekMs < 0 || direction != seekDirection)
            {
                seekStartAt = now;
                seekDirection = direction;
                seekOriginMs = seekingTargetMs >= 0 ? seekingTargetMs : stats.PositionMs;
            }
            // YouTube TV style: keep 1x for taps / first 0.5s, then step up 2x -> 4x -> 8x
            // while capping max step to ~2% of video duration so short videos don't overshoot.
            long baseStep = App.Config.Player.SeekStepSeconds * 1000L;
            double elapsed = (now - seekStartAt).TotalSeconds;
            int tier = 1;
            long step;
            if (elapsed < 0.5)
            {
                step = baseStep;
            }
            else
            {
                tier = elapsed < 2.0 ? 2 : elapsed < 4.0 ? 4 : 8;
                long maxStep = stats.DurationMs > 0
                    ? Math.Max(baseStep, Math.Min(baseStep * 8L, stats.DurationMs / 50))
                    : baseStep * 8L;
                step = Math.Min(baseStep * tier, maxStep);
            }
            step *= direction;
            long basePos = pendingSeekMs >= 0 ? pendingSeekMs : seekingTargetMs >= 0 ? seekingTargetMs : stats.PositionMs;
            seekingTargetMs = -1;
            pendingSeekMs = Math.Max(0, Math.Min(basePos + step, Math.Max(0, stats.DurationMs - 1000)));
            pendingSeekAt = now;
            if (chrome.Visibility)
            {
                UpdateChrome(now);
            }
            else
            {
                long deltaSec = (pendingSeekMs - seekOriginMs) / 1000L;
                string sign = deltaSec >= 0 ? "+" : "-";
                string absDelta = Math.Abs(deltaSec) >= 60
                    ? Format(Math.Abs(deltaSec) * 1000L)
                    : $"{Math.Abs(deltaSec)}s";
                string speedTag = longPressSeeking && tier > 1 ? $" ({tier}x)" : "";
                string arrows = direction < 0 ? "« " : " »";
                string hudText = direction < 0
                    ? $"{arrows}{sign}{absDelta}{speedTag}  ·  {Format(pendingSeekMs)}"
                    : $"{sign}{absDelta}{speedTag}{arrows}  ·  {Format(pendingSeekMs)}";
                ShowActionHud(hudText, 900, pendingSeekMs);
            }
            UpdateStoryboardPreview(pendingSeekMs);
        }

        private void CommitSeek()
        {
            StopHoldSeek();
            StopTapSeekTimer();
            long target = pendingSeekMs;
            pendingSeekMs = -1;
            seekDirection = 0;
            seekOriginMs = -1;
            HideStoryboardPreview();
            Seek(target);
        }

        private void Seek(long target)
        {
            if (live)
            {
                return;
            }
            seekingTargetMs = target;
            seekingUntil = DateTime.Now.AddMilliseconds(2500);
            noSkipUntil = DateTime.Now.AddSeconds(1.5);
            UpdateChrome(DateTime.Now);
            PlayerHandle h = playerHandle;
            if (h == null || !h.IsAlive)
            {
                return;
            }
            ShowLoading("", opaque: false);
            bool startWorker = false;
            lock (seekLock)
            {
                queuedSeekMs = target;
                if (!seekWorkerActive)
                {
                    seekWorkerActive = true;
                    startWorker = true;
                    System.Threading.Interlocked.Increment(ref seekingInFlight);
                }
            }
            if (!startWorker)
            {
                return;
            }
            Task.Run(() =>
            {
                try
                {
                    while (true)
                    {
                        long next;
                        lock (seekLock)
                        {
                            next = queuedSeekMs;
                            queuedSeekMs = -1;
                            if (next < 0)
                            {
                                seekWorkerActive = false;
                                break;
                            }
                        }
                        if (closing || !h.IsAlive)
                        {
                            break;
                        }
                        h.TryUse(p => NativeCore.PlayerSeek(p, next));
                    }
                }
                finally
                {
                    lock (seekLock)
                    {
                        seekWorkerActive = false;
                        queuedSeekMs = -1;
                    }
                    System.Threading.Interlocked.Decrement(ref seekingInFlight);
                }
            });
        }

        private void Toast(string text)
        {
            EnsureToast();
            toast.Text = "   " + text + "   ";
            toast.Show();
            toast.RaiseToTop();
            toastUntil = DateTime.Now.AddSeconds(2);
        }

        private void OpenCommentsSplit()
        {
            HideChrome();
            focus = Focus.Comments;
            EnsureCommentsPanel();
            commentsPanel.Open();
        }

        private void OpenDescriptionSplit()
        {
            HideChrome();
            focus = Focus.Comments;
            string title = item.IsList && info.Title.Length > 0 ? info.Title : item.Title;
            EnsureCommentsPanel();
            commentsPanel.OpenDescription(title, MetaLine(), info.Description);
        }

        private void OpenChaptersSplit()
        {
            if (chapters.Count == 0 || live)
            {
                return;
            }
            HideChrome();
            focus = Focus.Comments;
            long pos = pendingSeekMs >= 0 ? pendingSeekMs : seekingTargetMs >= 0 ? seekingTargetMs : stats.PositionMs;
            EnsureCommentsPanel();
            commentsPanel.OpenChapters(chapters, pos, SeekToChapter);
        }

        private void SeekToChapter(long targetMs)
        {
            if (ended)
            {
                App.Replace(new PlayerScreen(App, item, targetMs, maxHeight));
                return;
            }
            Seek(targetMs);
        }

        private void CloseCommentsSplit()
        {
            commentsPanel?.ClosePanel();
            focus = Focus.Hidden;
        }

        // The video plane is letterboxed and leaves the uncovered area empty: cover it in black.
        private void LayoutBars()
        {
            barA.Hide();
            barB.Hide();
            VideoQuality playing = info.Current;
            if (playing == null || playing.Width <= 0 || playing.Height <= 0)
            {
                return;
            }
            double aspect = playing.Width / (double)playing.Height;
            if (Math.Abs(aspect - 16.0 / 9.0) < 0.01)
            {
                return;
            }
            if (aspect < 16.0 / 9.0)
            {
                int side = (int)Math.Ceiling((1920 - 1080 * aspect) / 2);   // pillarbox: left / right
                barA.Size = new Size(side, 1080);
                barA.Position = new Position(0, 0);
                barB.Size = new Size(side, 1080);
                barB.Position = new Position(1920 - side, 0);
            }
            else
            {
                int band = (int)Math.Ceiling((1080 - 1920 / aspect) / 2);   // letterbox: top / bottom
                barA.Size = new Size(1920, band);
                barA.Position = new Position(0, 0);
                barB.Size = new Size(1920, band);
                barB.Position = new Position(0, 1080 - band);
            }
            barA.Show();
            barB.Show();
        }

        private List<VideoQuality> PanelQualities()
        {
            if (info.Qualities.Count > 0)
            {
                return info.Qualities;
            }
            var list = new List<VideoQuality>();
            foreach (int h in DefaultHeights)
            {
                list.Add(new VideoQuality { Height = h });
            }
            return list;
        }

        private static readonly string[] AudioRoleSuffixes =
        {
            " (original)", " [original]", " - original", " original",
            " (auto-dubbed)", " [auto-dubbed]", " - auto-dubbed", " auto-dubbed",
            " (descriptive)", " [descriptive]", " descriptive",
        };

        private string AudioName(string id)
        {
            AudioTrack a = info.AudioTracks.Find(t => t.Id == id);
            if (a != null && !string.IsNullOrEmpty(a.Name))
            {
                string name = a.Name.Trim();
                foreach (string suf in AudioRoleSuffixes)
                {
                    if (name.Length > suf.Length && name.EndsWith(suf, StringComparison.OrdinalIgnoreCase))
                    {
                        string stripped = name.Substring(0, name.Length - suf.Length).TrimEnd();
                        if (!string.IsNullOrEmpty(stripped)) return stripped;
                    }
                }
                return name;
            }
            return string.IsNullOrEmpty(id) ? T("default") : Languages.Name(id);
        }

        private static string SpeedLabel(double s) => s == 1.0 ? T("Normal") : Decimal(s.ToString("0.##", CultureInfo.InvariantCulture)) + "x";

        // "2160p (4K) · 60 fps · VP9 (HDR10)"; fps, codec, and HDR badge once the core has listed the formats.
        private static string QualityLabel(VideoQuality q)
        {
            string text = q.Height == 2160 ? "2160p (4K)" : q.Height == 1440 ? "1440p (2K)" : $"{q.Height}p";
            if (q.FpsNum > 0 && q.FpsDen > 1)
            {
                double exact = (double)q.FpsNum / q.FpsDen;
                text += $" · {exact.ToString("0.##", CultureInfo.InvariantCulture)} fps";
            }
            else if (q.Fps > 0)
            {
                text += $" · {q.Fps} fps";
            }
            string codec = q.Codec == "avc1" ? "H.264" : q.Codec == "vp9" ? "VP9" : q.Codec == "av01" ? "AV1" : "";
            if (codec.Length > 0)
            {
                text += " · " + codec;
            }
            if (q.Hdr)
            {
                string hdr = !string.IsNullOrEmpty(q.HdrMode) && q.HdrMode != "None" ? q.HdrMode : "HDR";
                text += $" ({hdr})";
            }
            return text;
        }

        private static string FormatColorTag(PlaybackInfo p)
        {
            string range = p.ColorTransfer switch
            {
                16 => "HDR PQ",
                18 => "HDR HLG",
                _ when p.ContainerHdr => "HDR",
                _ when p.Current != null && p.Current.Hdr => !string.IsNullOrEmpty(p.Current.HdrMode) ? p.Current.HdrMode : "HDR",
                _ => "SDR",
            };
            string primaries = p.ColorPrimaries switch
            {
                1 => "BT.709",
                5 or 6 => "BT.601",
                9 => "BT.2020",
                > 0 => $"p{p.ColorPrimaries}",
                _ => "",
            };
            string bits = p.ColorBits > 0 ? $"{p.ColorBits}b" : "";
            string lum = p.ColorRange == 2 ? "full" : p.ColorRange == 1 ? "tv" : "";
            var parts = new System.Collections.Generic.List<string>(4) { range };
            if (primaries.Length > 0) parts.Add(primaries);
            if (bits.Length > 0) parts.Add(bits);
            if (lum.Length > 0) parts.Add(lum);
            return string.Join(" ", parts);
        }

        private static string PipelineTag(PlaybackInfo p)
        {
            string cont = !string.IsNullOrEmpty(p.Container) ? p.Container : "?";
            string client = !string.IsNullOrEmpty(p.Client) ? $" | {p.Client}" : "";
            return $"{cont} · {FormatColorTag(p)}{client}";
        }

        private static string AudioCodecLabel(string codecs)
        {
            if (string.IsNullOrEmpty(codecs)) return "";
            if (codecs.StartsWith("mp4a.40.5", StringComparison.OrdinalIgnoreCase)) return $"HE-AAC ({codecs})";
            if (codecs.StartsWith("mp4a", StringComparison.OrdinalIgnoreCase)) return $"AAC ({codecs})";
            if (codecs.Equals("opus", StringComparison.OrdinalIgnoreCase)) return "Opus";
            if (codecs.Equals("ec-3", StringComparison.OrdinalIgnoreCase)) return "E-AC-3";
            if (codecs.Equals("ac-3", StringComparison.OrdinalIgnoreCase)) return "AC-3";
            return codecs;
        }

        // Raw view count -> "1.2M views" / "845 views".
        private static string FormatViews(string raw)
        {
            if (!long.TryParse(raw, out long n) || n <= 0)
            {
                return "";
            }
            return n >= 1_000 ? T("{0} views", FormatCount(n)) : n > 1 ? T("{0} views", n) : T("{0} view", n);
        }

        // 54321 -> "54K" / "54 k", 1234567 -> "1.2M" / "1,2 M" (suffixes and decimal mark from the app language).
        private static string FormatCount(long n)
        {
            string Short(double v) => Decimal(v.ToString(v < 10 ? "0.#" : "0", CultureInfo.InvariantCulture));
            return n >= 1_000_000_000 ? T("{0}B", Short(n / 1e9)) : n >= 1_000_000 ? T("{0}M", Short(n / 1e6))
                 : n >= 1_000 ? T("{0}K", Short(n / 1e3)) : n.ToString();
        }

        private static string Format(long ms)
        {
            var t = TimeSpan.FromMilliseconds(Math.Max(0, ms));
            return t.TotalHours >= 1 ? t.ToString(@"h\:mm\:ss") : t.ToString(@"m\:ss");
        }

        private static string SignedSeconds(long ms) => (ms >= 0 ? "+" : "−") + Format(Math.Abs(ms));

        // Automatic audio route detection + lip-sync compensation:
        //  - Checks Tizen AudioDevice.IsRunning on output endpoints so paired/connected Bluetooth headphones that are
        //    not the active TV sound output never lock playback onto +180 ms when switched to TV speaker / HDMI.
        //  - Active Bluetooth A2DP: uses live BlueZ MediaTransport1.Delay ('active' state) or 180 ms fallback.
        //  - When routed to TV speaker / HDMI / optical, applies saved HdmiAudioDelayMs.
        private static readonly Func<Tizen.Multimedia.AudioDevice, bool> AudioDeviceIsRunningGetter = BindAudioDeviceIsRunning();
        private static readonly System.Reflection.PropertyInfo AudioDeviceDirectionProp =
            typeof(Tizen.Multimedia.AudioDevice).GetProperty("IoDirection") ??
            typeof(Tizen.Multimedia.AudioDevice).GetProperty("Direction");
        private static string lastConfirmedAudioRoute;
        private static int lastProbedBtDelayMs;
        private static int audioRouteEventSeq;
        private static int audioEventsHooked;

        private static Func<Tizen.Multimedia.AudioDevice, bool> BindAudioDeviceIsRunning()
        {
            try
            {
                var prop = typeof(Tizen.Multimedia.AudioDevice).GetProperty("IsRunning");
                if (prop?.GetMethod != null && prop.PropertyType == typeof(bool))
                {
                    return (Func<Tizen.Multimedia.AudioDevice, bool>)Delegate.CreateDelegate(
                        typeof(Func<Tizen.Multimedia.AudioDevice, bool>), prop.GetMethod);
                }
            }
            catch (Exception)
            {
            }
            return null;
        }

        private static void OnAudioManagerRouteEvent<TSender, TArgs>(TSender sender, TArgs e)
        {
            System.Threading.Interlocked.Increment(ref audioRouteEventSeq);
        }

        private static void EnsureAudioRouteEventsHooked()
        {
            if (System.Threading.Interlocked.CompareExchange(ref audioEventsHooked, 1, 0) != 0)
            {
                return;
            }
            try
            {
                var openMethod = typeof(PlayerScreen).GetMethod(
                    nameof(OnAudioManagerRouteEvent),
                    System.Reflection.BindingFlags.NonPublic | System.Reflection.BindingFlags.Static);
                if (openMethod == null)
                {
                    return;
                }
                foreach (var evt in typeof(Tizen.Multimedia.AudioManager).GetEvents(
                             System.Reflection.BindingFlags.Public | System.Reflection.BindingFlags.Static))
                {
                    string n = evt.Name;
                    if (n.IndexOf("Running", StringComparison.OrdinalIgnoreCase) < 0 &&
                        n.IndexOf("Connection", StringComparison.OrdinalIgnoreCase) < 0 &&
                        n.IndexOf("Device", StringComparison.OrdinalIgnoreCase) < 0)
                    {
                        continue;
                    }
                    try
                    {
                        var handlerType = evt.EventHandlerType;
                        var invoke = handlerType?.GetMethod("Invoke");
                        var parms = invoke?.GetParameters();
                        if (parms == null || parms.Length != 2 || invoke.ReturnType != typeof(void) ||
                            parms[0].ParameterType.IsByRef || parms[1].ParameterType.IsByRef)
                        {
                            continue;
                        }
                        var closed = openMethod.MakeGenericMethod(parms[0].ParameterType, parms[1].ParameterType);
                        var handler = Delegate.CreateDelegate(handlerType, closed, throwOnBindFailure: false);
                        if (handler != null)
                        {
                            evt.AddEventHandler(null, handler);
                        }
                    }
                    catch (Exception)
                    {
                    }
                }
            }
            catch (Exception)
            {
            }
        }

        private static bool IsOutputAudioDevice(Tizen.Multimedia.AudioDevice dev, string kind)
        {
            if (kind.IndexOf("Mic", StringComparison.OrdinalIgnoreCase) >= 0 ||
                (kind.IndexOf("Voice", StringComparison.OrdinalIgnoreCase) >= 0 &&
                 kind.IndexOf("Media", StringComparison.OrdinalIgnoreCase) < 0))
            {
                return false;
            }
            if (AudioDeviceDirectionProp != null)
            {
                try
                {
                    string dir = AudioDeviceDirectionProp.GetValue(dev)?.ToString();
                    if (string.Equals(dir, "In", StringComparison.OrdinalIgnoreCase) ||
                        string.Equals(dir, "Input", StringComparison.OrdinalIgnoreCase))
                    {
                        return false;
                    }
                }
                catch (Exception)
                {
                }
            }
            return true;
        }

        private static (string route, int delayMs) ComputeAudioSyncTarget(int hdmiDelayMs, bool streamPlaying)
        {
            EnsureAudioRouteEventsHooked();
            bool hasBt = false;
            bool hasExt = false;
            bool btRunning = false;
            bool extRunning = false;
            bool tvRunning = false;
            bool canCheckRunning = AudioDeviceIsRunningGetter != null;
            try
            {
                foreach (var dev in Tizen.Multimedia.AudioManager.GetConnectedDevices())
                {
                    string kind = dev.Type.ToString();
                    if (!IsOutputAudioDevice(dev, kind))
                    {
                        continue;
                    }
                    bool running = false;
                    if (canCheckRunning)
                    {
                        try
                        {
                            running = AudioDeviceIsRunningGetter(dev);
                        }
                        catch (Exception)
                        {
                            canCheckRunning = false;
                        }
                    }
                    if (kind.IndexOf("Bluetooth", StringComparison.OrdinalIgnoreCase) >= 0)
                    {
                        hasBt = true;
                        if (running) btRunning = true;
                    }
                    else if (kind.IndexOf("Hdmi", StringComparison.OrdinalIgnoreCase) >= 0 ||
                             kind.IndexOf("Spdif", StringComparison.OrdinalIgnoreCase) >= 0 ||
                             kind.IndexOf("Optical", StringComparison.OrdinalIgnoreCase) >= 0 ||
                             kind.IndexOf("External", StringComparison.OrdinalIgnoreCase) >= 0 ||
                             kind.IndexOf("Usb", StringComparison.OrdinalIgnoreCase) >= 0)
                    {
                        hasExt = true;
                        if (running) extRunning = true;
                    }
                    else if (running)
                    {
                        tvRunning = true;
                    }
                }
            }
            catch (Exception)
            {
            }

            if (!hasBt)
            {
                System.Threading.Volatile.Write(ref lastConfirmedAudioRoute, null);
                System.Threading.Volatile.Write(ref lastProbedBtDelayMs, 0);
                return (hasExt ? "ext" : "tv", hdmiDelayMs);
            }

            if (canCheckRunning)
            {
                if (btRunning)
                {
                    System.Threading.Volatile.Write(ref lastConfirmedAudioRoute, "bt");
                    int probed = NativeCore.BtAudioDelayMs();
                    if (probed > 0)
                    {
                        System.Threading.Volatile.Write(ref lastProbedBtDelayMs, probed);
                        return ("bt", probed);
                    }
                    int cachedBt = System.Threading.Volatile.Read(ref lastProbedBtDelayMs);
                    return ("bt", cachedBt > 0 ? cachedBt : 180);
                }

                if (tvRunning || extRunning || streamPlaying)
                {
                    string nonBtRoute = (extRunning || (!tvRunning && hasExt)) ? "ext" : "tv";
                    System.Threading.Volatile.Write(ref lastConfirmedAudioRoute, nonBtRoute);
                    return (nonBtRoute, hdmiDelayMs);
                }

                string prevRoute = System.Threading.Volatile.Read(ref lastConfirmedAudioRoute);
                if (prevRoute == "tv" || prevRoute == "ext")
                {
                    return (hasExt ? "ext" : "tv", hdmiDelayMs);
                }
                if (prevRoute == "bt")
                {
                    int probed = NativeCore.BtAudioDelayMs();
                    if (probed > 0)
                    {
                        System.Threading.Volatile.Write(ref lastProbedBtDelayMs, probed);
                        return ("bt", probed);
                    }
                    int cachedBt = System.Threading.Volatile.Read(ref lastProbedBtDelayMs);
                    return ("bt", cachedBt > 0 ? cachedBt : 180);
                }

                int coldProbe = NativeCore.BtAudioDelayMs();
                if (coldProbe > 0)
                {
                    System.Threading.Volatile.Write(ref lastConfirmedAudioRoute, "bt");
                    System.Threading.Volatile.Write(ref lastProbedBtDelayMs, coldProbe);
                    return ("bt", coldProbe);
                }
                return (hasExt ? "ext" : "tv", hdmiDelayMs);
            }

            int fallbackProbed = NativeCore.BtAudioDelayMs();
            if (fallbackProbed > 0) return ("bt", fallbackProbed);
            if (fallbackProbed < 0 && !hasExt) return ("bt", 180);
            return (hasExt ? "ext" : "tv", hdmiDelayMs);
        }

        private void SyncBluetoothAudioDelay(DateTime now)
        {
            if (pendingSeekMs >= 0 || seekingTargetMs >= 0 || stats.Seeking != 0 ||
                System.Threading.Volatile.Read(ref seekingInFlight) > 0)
            {
                return;
            }
            lastBtCheck = now;
            PlayerHandle h = playerHandle;
            if (h == null || !h.IsAlive)
            {
                return;
            }
            int gen = startGen;
            int hdmiDelay = App.Config.Player.HdmiAudioDelayMs;
            bool streamPlaying = playbackStarted && stats.State == 3 && stats.PositionMs >= 400 && stats.Reconnecting == 0;
            if (System.Threading.Interlocked.CompareExchange(ref btCheckInFlight, 1, 0) != 0)
            {
                return;
            }
            UiGuard.Fire("PlayerScreen.BtSync", async () =>
            {
                try
                {
                    var (route, delayMs) = await Task.Run(() => ComputeAudioSyncTarget(hdmiDelay, streamPlaying));
                    if (closing || gen != startGen || h != playerHandle || !h.IsAlive)
                    {
                        return;
                    }
                    bool routeChanged = !string.Equals(route, activeAudioRoute, StringComparison.Ordinal);
                    activeAudioRoute = route;
                    NativeCore.SetDefaultAudioDelay(delayMs);
                    if (delayMs != appliedAudioDelayMs && (routeChanged || Math.Abs(delayMs - appliedAudioDelayMs) >= 15))
                    {
                        noSkipUntil = DateTime.Now.AddSeconds(1.5);
                        bool ok = await Task.Run(() =>
                            System.Threading.Volatile.Read(ref closingFlag) == 0 &&
                            System.Threading.Volatile.Read(ref startGen) == gen &&
                            h.TryUse(p => NativeCore.PlayerSetAudioDelay(p, delayMs)));
                        if (ok && !closing && gen == startGen && h == playerHandle)
                        {
                            appliedAudioDelayMs = delayMs;
                        }
                    }
                }
                finally
                {
                    System.Threading.Interlocked.Exchange(ref btCheckInFlight, 0);
                }
            });
        }
    }
}

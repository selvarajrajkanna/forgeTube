using System;
using System.Collections.Generic;
using ForgeTube.Config;
using ForgeTube.Data;
using ForgeTube.Ui;
using Tizen.NUI;
using Tizen.NUI.BaseComponents;
using static ForgeTube.I18n;

namespace ForgeTube
{
    public class App : NUIApplication
    {
        private readonly List<Screen> stack = new List<Screen>();
        private ConfirmDialog dialog;   // open modal question: gets every key
        private View cardMenuScrim;
        private ListPanel cardMenu;
        private List<Action> cardMenuActions;
        private Splash splash;          // launch screen: keys wait until it is gone

        public AppConfig Config { get; private set; }
        public HomeScreen Home { get; private set; }
        public IntPtr EcoreWindow { get; private set; }

        protected override void OnCreate()
        {
            long onCreateT0 = Util.Prof.Now();
            base.OnCreate();
            BugReport.Init(DirectoryInfo.Data);
            UiGuard.Init(this);

            Window window = Window.Default;
            // Keep browsing opaque; the player clears the background for the video plane.
            window.BackgroundColor = Color.Black;
            window.KeyEvent += OnKeyEvent;
            MediaKeyGrabber.GrabMediaKeys(window);

            string crash = BugReport.TakeCrash();
            long splashT0 = Util.Prof.Now();
            splash = new Splash(() => Home != null && Home.HasContent);
            splash.Closed += () => UiGuard.Run("splash closed", () =>
            {
                Util.Prof.RecordTicks("app.Splash.visible", splashT0);
                splash = null;
                if (crash != null && !ShowingReport)
                {
                    PushReport(crash, false);
                }
            });
            window.Add(splash);

            string resDir = DirectoryInfo.Resource;
            string dataDir = DirectoryInfo.Data;
            string cacheDir = DirectoryInfo.Cache;
            Util.Prof.RecordTicks("app.OnCreate", onCreateT0);
            UiGuard.Fire("startup", () => StartAppAsync(window, resDir, dataDir, cacheDir));
        }

        private async System.Threading.Tasks.Task StartAppAsync(Window window, string resDir, string dataDir, string cacheDir)
        {
            YouTube.AsyncScope prefetchedScope = null;
            try
            {
                string prefetchedKey = null;
                System.Threading.Tasks.Task<FeedPage> prefetchedFeed = null;
                using (Util.Prof.Scope("app.StartAsync.coreInit"))
                {
                    await System.Threading.Tasks.Task.Run(() =>
                    {
                        // Managed first: the UI language for the report screen if the core does not load.
                        Config = AppConfig.Load(dataDir);
                        Ui.Widgets.ClearQrCache();
                        NativeCore.EnsureLoaded();
                        EnableDevLog(resDir);
                        NativeCore.Init(dataDir);
                        NativeCore.ThumbInit(cacheDir);
                        BugReport.CoreLoaded = true;
                        LocalStore.Init(dataDir);
                        NativeCore.SetLocale(Config.Language, Config.Region);

                        // Overlap the first feed network RTT with HomeScreen/Rail/skeleton construction on the UI thread.
                        if (YouTube.SignedIn())
                        {
                            prefetchedScope = new YouTube.AsyncScope();
                            prefetchedKey = "home";
                            prefetchedFeed = YouTube.Browse("FEwhat_to_watch", "", prefetchedScope);
                        }
                        else
                        {
                            foreach (HomeRow row in Config.HomeRows)
                            {
                                if (row.Visible)
                                {
                                    prefetchedScope = new YouTube.AsyncScope();
                                    prefetchedKey = "search:" + row.Query;
                                    prefetchedFeed = YouTube.Search(row.Query, "", prefetchedScope);
                                    break;
                                }
                            }
                        }
                        if (prefetchedFeed != null)
                        {
                            _ = prefetchedFeed.ContinueWith(t =>
                            {
                                FeedPage page = t.Result;
                                if (page == null) return;
                                static void PrefetchList(List<VideoItem> list, int cap)
                                {
                                    if (list == null) return;
                                    int n = Math.Min(list.Count, cap);
                                    for (int i = 0; i < n; i++)
                                    {
                                        VideoItem vi = list[i];
                                        if (!string.IsNullOrEmpty(vi.Thumbnail)) NativeCore.ThumbPrefetch(vi.Thumbnail);
                                        if (!string.IsNullOrEmpty(vi.ChannelAvatar)) NativeCore.ThumbPrefetch(vi.ChannelAvatar);
                                    }
                                }
                                PrefetchList(page.Items, 8);
                                if (page.Shelves != null)
                                {
                                    int sCount = Math.Min(page.Shelves.Count, 2);
                                    for (int s = 0; s < sCount; s++)
                                    {
                                        PrefetchList(page.Shelves[s].Items, 5);
                                    }
                                }
                            }, System.Threading.CancellationToken.None,
                               System.Threading.Tasks.TaskContinuationOptions.OnlyOnRanToCompletion,
                               System.Threading.Tasks.TaskScheduler.Default);
                        }
                    });
                }
                EcoreWindow = GetEcoreWindow(window);
                Util.Prof.AttachWindow(window);
                Card.NoteNavigation();
                using (Util.Prof.Scope("ui.HomeScreen.ctor"))
                {
                    Home = new HomeScreen(this);
                }
                if (prefetchedFeed != null)
                {
                    Home.SetInitialPrefetch(prefetchedKey, prefetchedFeed, prefetchedScope);
                    prefetchedScope = null; // owned by HomeScreen now
                }
                Home.InitialFeedLoaded += () => UiGuard.Fire("remote config", RefreshRemote);
                Push(Home);
                splash?.RaiseToTop();
            }
            catch (Exception e)
            {
                prefetchedScope?.Dispose();
                // Typically libomegacore.so failing to load on a TV we never tested: say so instead of
                // dropping back to the TV's menu.
                Tizen.Log.Error("forgetube", "startup: " + e);
                if (BugReport.CoreLoaded)
                {
                    NativeCore.Log("startup: " + e);
                }
                if (splash != null)
                {
                    splash.Dismiss();
                    splash = null;
                }
                PushReport(BugReport.Describe(e), true);
            }
        }

        // Dev builds only: res/dev.json is generated by scripts/build-app.sh when OMEGA_DEV_LOG=host:port
        // is set, and mirrors the core log to that UDP listener (scripts/serve-test-media.sh).
        private static void EnableDevLog(string resDir)
        {
            try
            {
                string path = System.IO.Path.Combine(resDir, "dev.json");
                if (!System.IO.File.Exists(path))
                {
                    return;
                }
                object dev = Util.Json.Parse(System.IO.File.ReadAllText(path));
                string host = Util.Json.Str(dev, "logHost");
                if (host.Length > 0)
                {
                    NativeCore.LogInitUdp(host, (int)Util.Json.Num(dev, "logPort", 5555));
                }
            }
            catch (Exception e)
            {
                Tizen.Log.Error("forgetube", "dev.json: " + e.Message);
            }
        }

        // Remote config (InnerTube clients...) off the UI thread, after the initial Home feed finishes loading.
        // ConfigRefresh and YtPrewarmVisitor run in parallel (visitorData is usually already harvested from Home browse).
        // Decipher prewarm is deferred 2.5s and yields to any active video open so it never competes with startup.
        private static async System.Threading.Tasks.Task RefreshRemote()
        {
            var cfgTask = System.Threading.Tasks.Task.Run(() => YouTube.Call(NativeCore.ConfigRefresh()));
            var visTask = System.Threading.Tasks.Task.Run(() => NativeCore.YtPrewarmVisitor());
            await System.Threading.Tasks.Task.WhenAll(cfgTask, visTask);
            await System.Threading.Tasks.Task.Delay(2500);
            await System.Threading.Tasks.Task.Run(() => NativeCore.YtPrewarmDecipher());
        }

        public void Push(Screen screen)
        {
            long t0 = Util.Prof.Now();
            Screen top = stack.Count > 0 ? stack[stack.Count - 1] : null;
            if (top != null)
            {
                top.OnHide();
                top.Root.Hide();
            }
            stack.Add(screen);
            Window.Default.Add(screen.Root);
            FadeInScreen(screen, 32);
            try
            {
                screen.OnShow();
            }
            catch (Exception)
            {
                // Half-shown screen: take it back off so the caller's error report lands on a sane stack.
                stack.Remove(screen);
                Window.Default.Remove(screen.Root);
                if (top != null)
                {
                    top.Root.Show();
                    try
                    {
                        top.OnShow();
                    }
                    catch (Exception again)
                    {
                        Tizen.Log.Error("forgetube", "re-show after failed push: " + again.Message);
                    }
                }
                throw;
            }
            Util.Prof.RecordTicks("ui.Push." + screen.GetType().Name, t0);
        }

        private bool ShowingReport => stack.Count > 0 && (stack[stack.Count - 1] is ReportScreen || stack[stack.Count - 1] is SafeErrorScreen);
        private bool reporting;
        private Animation screenFade;

        private void FadeInScreen(Screen screen, int offsetX = 0)
        {
            if (screen == null || screen is PlayerScreen)
            {
                return;
            }
            if (offsetX != 0)
            {
                screenFade = Widgets.SlideFadeIn(screen.Root, 0, 0, offsetX, 0, screenFade, 185);
            }
            else
            {
                screenFade = Widgets.FadeIn(screen.Root, screenFade, 160);
            }
        }

        // A UI error caught by UiGuard: shown as a bug report over the current screen; Back returns to the app.
        // While a report is on screen further errors are only logged (no report loops).
        public void ShowError(string where, Exception e)
        {
            if (reporting || ShowingReport)
            {
                return;
            }
            reporting = true;
            try
            {
                if (splash != null)
                {
                    splash.Dismiss();   // stops timers/animations and hands the remote back
                    splash = null;
                }
                if (dialog != null)
                {
                    Window.Default.Remove(dialog);
                    dialog.Dispose();
                    dialog = null;
                }
                PushReport(BugReport.Describe(e) + "\n(in " + where + ")", false, true);
            }
            finally
            {
                reporting = false;
            }
        }

        // The full report screen, or the bare SafeErrorScreen when that one cannot be built on this TV.
        private void PushReport(string text, bool fatal, bool recovered = false)
        {
            try
            {
                Push(new ReportScreen(this, text, fatal, recovered));
                return;
            }
            catch (Exception e)
            {
                Tizen.Log.Error("forgetube", "report screen: " + e);
                text += "\n\nreport screen: " + e.GetType().Name + ": " + e.Message;
            }
            try
            {
                Push(new SafeErrorScreen(this, text, fatal));
            }
            catch (Exception e)
            {
                Tizen.Log.Error("forgetube", "safe error screen: " + e);
            }
        }

        public void Pop(bool showBelow = true)
        {
            if (stack.Count <= 1)
            {
                if (showBelow)
                {
                    Confirm(I18n.T("Do you want to quit forgetube?"), Exit);
                }
                return;
            }
            Screen top = stack[stack.Count - 1];
            bool wasReport = top is ReportScreen || top is SafeErrorScreen;
            stack.RemoveAt(stack.Count - 1);
            try
            {
                top.OnHide();
            }
            catch (Exception e)
            {
                Tizen.Log.Error("forgetube", "pop OnHide: " + e);
            }
            try
            {
                top.OnDestroy();
                Window.Default.Remove(top.Root);
                top.Root.Dispose();
            }
            catch (Exception e)
            {
                Tizen.Log.Error("forgetube", "pop Dispose: " + e);
            }
            if (!showBelow)
            {
                return;
            }
            Screen below = stack[stack.Count - 1];
            below.Root.Show();
            FadeInScreen(below, -28);
            if (wasReport)
            {
                // Never trap the user in a report-screen loop if the screen behind it also throws on re-show.
                try
                {
                    below.OnShow();
                }
                catch (Exception e)
                {
                    Tizen.Log.Error("forgetube", "re-show after report: " + e);
                    if (BugReport.CoreLoaded)
                    {
                        NativeCore.Log("re-show after report: " + e);
                    }
                }
            }
            else
            {
                below.OnShow();
            }
        }

        // A screen rebuilding itself: on the stack (Replace) or hosted beside the home rail.
        public void ReplaceScreen(Screen old, Screen replacement)
        {
            if (stack.Count > 0 && stack[stack.Count - 1] == old)
            {
                Replace(replacement);
            }
            else
            {
                Home.ReplaceEmbedded(old, replacement);
            }
        }

        // Swaps the top screen (e.g. the player moving on to the next video).
        public void Replace(Screen screen)
        {
            if (stack.Count == 0)
            {
                Push(screen);
                return;
            }
            Screen top = stack[stack.Count - 1];
            stack.RemoveAt(stack.Count - 1);
            try
            {
                top.OnHide();
            }
            catch (Exception e)
            {
                Tizen.Log.Error("forgetube", "replace OnHide: " + e);
            }
            try
            {
                top.OnDestroy();
                Window.Default.Remove(top.Root);
                top.Root.Dispose();
            }
            catch (Exception e)
            {
                Tizen.Log.Error("forgetube", "replace Dispose: " + e);
            }
            stack.Add(screen);
            Window.Default.Add(screen.Root);
            FadeInScreen(screen, 32);
            try
            {
                screen.OnShow();
            }
            catch (Exception)
            {
                stack.Remove(screen);
                try
                {
                    screen.OnHide();
                    screen.OnDestroy();
                }
                catch (Exception)
                {
                }
                Window.Default.Remove(screen.Root);
                screen.Root.Dispose();
                Window.Default.BackgroundColor = Color.Black;
                if (stack.Count > 0)
                {
                    Screen below = stack[stack.Count - 1];
                    below.Root.Show();
                    try
                    {
                        below.OnShow();
                    }
                    catch (Exception again)
                    {
                        Tizen.Log.Error("forgetube", "re-show after failed replace: " + again.Message);
                    }
                }
                throw;
            }
        }

        // A playlist card opens the list to pick from; a mix (endless) plays right away.
        // Yes / No question over the current screen; onYes runs after it closes.
        public void Confirm(string question, Action onYes)
        {
            if (dialog != null)
            {
                return;
            }
            dialog = new ConfirmDialog(question, onYes);
            dialog.Closed += () => dialog = null;
            Window.Default.Add(dialog);
        }

        public static bool IsCardMenuKey(string key) =>
            key == "XF86Menu" || key == "Menu" || key == "XF86Info" || key == "Info"
            || key == "XF86Tools" || key == "XF86Red";

        public void OpenCardMenu(VideoItem item, Action onProgressChanged = null)
        {
            if (item == null || dialog != null || cardMenu != null)
            {
                return;
            }
            var entries = new List<ListPanel.Item>();
            var actions = new List<Action>();
            entries.Add(new ListPanel.Item { Text = T("Play") });
            actions.Add(() => Play(item));

            double prog = LocalStore.HasPosition(item.Id) ? LocalStore.Progress(item.Id) : item.WatchedPercent / 100.0;
            if (!item.IsList && !item.Live && prog > 0.01)
            {
                entries.Add(new ListPanel.Item { Text = T("Play from start") });
                actions.Add(() =>
                {
                    Card.CancelPendingPreload();
                    Push(new PlayerScreen(this, item, 0));
                });
            }
            if (!item.IsList && !string.IsNullOrEmpty(item.Id))
            {
                entries.Add(new ListPanel.Item
                {
                    Text = T("Go to channel"),
                    Detail = string.IsNullOrEmpty(item.Channel) ? null : item.Channel,
                });
                actions.Add(() => OpenChannelForVideo(item));
            }
            if (!item.IsList && !item.Live && prog < 0.98)
            {
                entries.Add(new ListPanel.Item { Text = T("Mark as watched") });
                actions.Add(() =>
                {
                    LocalStore.MarkWatched(item.Id);
                    onProgressChanged?.Invoke();
                });
            }
            if (!item.IsList && !item.Live && (LocalStore.HasPosition(item.Id) || item.WatchedPercent > 1))
            {
                entries.Add(new ListPanel.Item { Text = T("Reset progress") });
                actions.Add(() =>
                {
                    LocalStore.ClearPosition(item.Id);
                    item.WatchedPercent = 0;
                    onProgressChanged?.Invoke();
                });
            }

            cardMenuScrim = new View { Size = new Size(1920, 1080), BackgroundColor = new Color(0f, 0f, 0f, 0.55f) };
            cardMenu = new ListPanel();
            cardMenuActions = actions;
            Window.Default.Add(cardMenuScrim);
            Window.Default.Add(cardMenu);
            int menuW = 540;
            int menuH = 64 + Math.Min(entries.Count, 8) * 52 + 16;
            cardMenu.Open(item.Title ?? T("Options"), entries, (1920 - menuW) / 2, (1080 + menuH) / 2, menuW, alignLeft: true);
        }

        private void CloseCardMenu()
        {
            if (cardMenu != null)
            {
                Window.Default.Remove(cardMenu);
                cardMenu.Dispose();
                cardMenu = null;
            }
            if (cardMenuScrim != null)
            {
                Window.Default.Remove(cardMenuScrim);
                cardMenuScrim.Dispose();
                cardMenuScrim = null;
            }
            cardMenuActions = null;
        }

        private void OpenChannelForVideo(VideoItem item)
        {
            UiGuard.Fire("App.OpenChannelForVideo", async () =>
            {
                VideoDetails d = await YouTube.Details(item.Id);
                if (d != null && string.IsNullOrEmpty(d.Error) && !string.IsNullOrEmpty(d.ChannelId))
                {
                    Push(new ChannelScreen(this, d.ChannelId,
                        string.IsNullOrEmpty(d.Channel) ? (item.Channel ?? "") : d.Channel,
                        d.ChannelAvatar, d.Subscribed));
                }
            });
        }

        public void Play(VideoItem item)
        {
            Card.CancelPendingPreload();
            if (item.Kind == "playlist")
            {
                Push(new PlaylistScreen(this, item));
                return;
            }
            Push(new PlayerScreen(this, item));
        }

        private void OnKeyEvent(object sender, Window.KeyEventArgs e)
        {
            UiGuard.Run("key", () => HandleKey(e));
        }

        private void HandleKey(Window.KeyEventArgs e)
        {
            if (stack.Count == 0 || splash != null)
            {
                return;
            }
            string key = e.Key.KeyPressedName;
            if (e.Key.KeyCode == 65376 && string.IsNullOrEmpty(key))
            {
                key = "Done";
            }
            if (e.Key.State == Key.StateType.Up)
            {
                if (dialog == null && cardMenu == null)
                {
                    stack[stack.Count - 1].OnKeyUp(key);
                }
                return;
            }
            if (e.Key.State != Key.StateType.Down)
            {
                return;
            }
            long t0 = Util.Prof.Now();
            string screenName = stack[stack.Count - 1].GetType().Name;
            UiWork.KeyPressed();   // deferred card filling yields to navigation
            if (key == "Up" || key == "Down" || key == "Left" || key == "Right" || key == "Return")
            {
                Card.NoteNavigation();
            }
            if (dialog != null)
            {
                dialog.OnKey(key);
            }
            else if (cardMenu != null)
            {
                if (key == "Up")
                {
                    cardMenu.Move(-1);
                }
                else if (key == "Down")
                {
                    cardMenu.Move(1);
                }
                else if (key == "Return")
                {
                    int idx = cardMenu.Index;
                    Action act = cardMenuActions != null && idx >= 0 && idx < cardMenuActions.Count
                        ? cardMenuActions[idx] : null;
                    CloseCardMenu();
                    act?.Invoke();
                }
                else if (key == "XF86Back" || key == "Escape" || IsCardMenuKey(key))
                {
                    CloseCardMenu();
                }
            }
            else if (!stack[stack.Count - 1].OnKey(key) && (key == "XF86Back" || key == "Escape"))
            {
                Pop();
            }
            Util.Prof.RecordTicks("ui.key", t0);
            Util.Prof.RecordTicks("ui.key." + screenName, t0);
            Util.Prof.OnNavigationKey(key ?? "", screenName);
        }

        protected override void OnResume()
        {
            UiGuard.Run("resume", () =>
            {
                if (stack.Count > 0)
                {
                    Screen top = stack[stack.Count - 1];
                    if (!top.Root.Visibility)
                    {
                        top.Root.Show();
                        top.OnShow();
                    }
                    else
                    {
                        top.OnResume();
                    }
                }
            });
            base.OnResume();
        }

        protected override void OnPause()
        {
            UiGuard.Run("pause", () =>
            {
                if (stack.Count > 0)
                {
                    stack[stack.Count - 1].OnPause();
                }
                Data.LocalStore.Flush();
            });
            base.OnPause();
        }

        protected override void OnTerminate()
        {
            MediaKeyGrabber.ReleaseMediaKeys();
            while (stack.Count > 1)
            {
                Pop(showBelow: false);
            }
            if (stack.Count == 1)
            {
                try
                {
                    stack[0].OnHide();
                }
                catch (Exception)
                {
                }
            }
            if (screenFade != null)
            {
                screenFade.Stop();
                screenFade.Dispose();
                screenFade = null;
            }
            Data.LocalStore.Flush(sync: true);
            Ui.Widgets.ClearQrCache();
            PlayerScreen.WaitPendingTeardown(1500);
            base.OnTerminate();
        }

        // Ecore_Wl2_Window* of the NUI window. TizenFX 8 keeps the accessor internal, so go through reflection.
        public static IntPtr GetEcoreWindow(Window window)
        {
            var method = typeof(Window).GetMethod("GetNativeWindowHandler",
                System.Reflection.BindingFlags.Instance | System.Reflection.BindingFlags.Public | System.Reflection.BindingFlags.NonPublic);
            return method != null ? (IntPtr)method.Invoke(window, null) : IntPtr.Zero;
        }

        private static void Main(string[] args)
        {
            new App().Run(args);
        }
    }
}

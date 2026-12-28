using System;
using System.Collections.Generic;
using System.Threading.Tasks;
using ForgeTube.Config;
using ForgeTube.Data;
using Tizen.NUI;
using Tizen.NUI.BaseComponents;
using static ForgeTube.I18n;

namespace ForgeTube.Ui
{
    // SmartTube-style main screen: the rail (Home, Search, Subscriptions, History, the user's sections, then
    // Account / Settings) and, beside it, the selected entry. Moving in the rail opens the entry under the focus
    // after a short pause; Right / OK enters it, Left from its left edge or Back comes back to the rail.
    // Home shows YouTube's rows by topic, feeds a grid; Search, Account and Settings are whole screens hosted
    // beside the rail (scaled down a little, so their 1920-wide layouts fit).
    // Switching entries must not stall the remote: each entry keeps its own view once built (switching is a
    // show / hide; Home and Subscriptions refresh in the background each time, other feeds once older than
    // StaleAfter), and while the remote rests the entries not opened yet are built ahead (Prewarm).
    public class HomeScreen : Screen
    {
        private class Section
        {
            public string Key, Title, Icon, EmptyText;
            public Func<string, Task<FeedPage>> Loader;   // null: nothing to show (signed out) or a hosted screen
            public bool Shelves;                          // rows by topic (Home) instead of a grid
            public bool RefreshOnOpen;                    // new content each time it is opened (recommendations)
            public Func<Screen> Embed;                    // a screen shown beside the rail
        }

        private const int ContentX = Theme.RailWidth + 20;
        private const int GridTop = 110;
        private const int OpenDelayMs = 350;   // pause on a rail entry before it opens
        private const int EmbedX = Theme.RailWidth;
        private const float EmbedScale = (1920f - EmbedX) / 1920f;
        private static readonly TimeSpan StaleAfter = TimeSpan.FromMinutes(5);
        private static readonly TimeSpan RefreshCooldown = TimeSpan.FromSeconds(45);
        private const int PrewarmIdleMs = 2500;   // remote untouched that long: build one entry ahead
        private const int MaxCachedFeeds = 4;     // LRU cap on retained feed views

        private readonly List<Section> sections = new List<Section>();
        private readonly Dictionary<string, Screen> embedded = new Dictionary<string, Screen>();
        private readonly TextLabel header;
        private readonly TextLabel counterLabel;
        private readonly TextLabel hintLabel;
        private string lastCounterText = "";
        private string lastHintText = "";
        private bool hintShown = true;
        private readonly Dictionary<string, View> feeds = new Dictionary<string, View>();   // FeedGrid / ShelfList
        private readonly List<string> feedOrder = new List<string>();
        private readonly Dictionary<string, DateTime> loadedAt = new Dictionary<string, DateTime>();
        private readonly View feedHost;
        private View feedView;     // feed on display, if any
        private readonly View embedHost;
        private Rail rail;
        private Screen shown;      // hosted screen on display, if any
        private Timer openTimer, prewarmTimer;
        private Animation sectionAnim;
        private bool prewarmDone;
        private string signature;  // sections as last built: rebuild the rail only when they change
        private int current;       // section shown beside the rail
        private bool inRail;
        private bool avatarFocused;  // focus is on the top-left profile avatar (above the rail entries)
        private bool dirty = true;
        private bool initialFeedNotified;
        private readonly List<IFeedView> pendingUnloads = new List<IFeedView>();
        private View pendingWakeView;
        private string pendingRefreshKey;
        private bool pendingRefreshStale;
        private readonly Func<bool> sectionWorkPump;
        private string prefetchedKey;
        private Task<FeedPage> prefetchedFeed;
        private YouTube.AsyncScope prefetchedScope;
        public event Action InitialFeedLoaded;

        public HomeScreen(App app) : base(app)
        {
            sectionWorkPump = PumpSectionWork;
            Root.BackgroundColor = Theme.Background;
            header = Widgets.Label("", Theme.TitleSize + 2, Theme.Text, 1200);
            header.Position = new Position(ContentX + Theme.FocusMargin, 44);
            Root.Add(header);
            counterLabel = Widgets.Label("", Theme.SmallSize, Theme.TextDim, 200, 36);
            counterLabel.HorizontalAlignment = HorizontalAlignment.End;
            counterLabel.VerticalAlignment = VerticalAlignment.Center;
            counterLabel.Position = new Position(1680, 50);
            Root.Add(counterLabel);
            feedHost = new View { Size = new Size(1920, 1080) };   // under the rail, which is added last
            Root.Add(feedHost);
            hintLabel = Widgets.Label("", Theme.SmallSize - 1, Theme.TextMuted, 1600, 30);
            hintLabel.Position = new Position(ContentX + Theme.FocusMargin, 1044);
            Root.Add(hintLabel);
            embedHost = new View { Position = new Position(EmbedX, 0), Size = new Size(1920 - EmbedX, 1080),
                                   ClippingMode = ClippingModeType.ClipToBoundingBox };
            embedHost.Hide();
            Root.Add(embedHost);
        }

        private IFeedView Feed => feedView as IFeedView;

        // Something to look at: rows of the open feed, placeholders while loading, or a hosted screen.
        public bool HasContent => Feed == null || Feed.Count > 0 || Feed.ShowingPlaceholders;

        private void DropEmbedded(string key)
        {
            embedded[key].OnDestroy();
            embedHost.Remove(embedded[key].Root);
            embedded[key].Root.Dispose();
            embedded.Remove(key);
        }

        // Sections or the account changed: rebuild the rail and reload at the next safe point.
        public void InvalidateRows()
        {
            dirty = true;
        }

        // A hosted screen replacing itself (Settings after an app language change).
        public void ReplaceEmbedded(Screen old, Screen replacement)
        {
            foreach (KeyValuePair<string, Screen> e in embedded)
            {
                if (e.Value != old)
                {
                    continue;
                }
                old.SetFocused(false);
                old.OnHide();
                old.OnDestroy();
                embedHost.Remove(old.Root);
                old.Root.Dispose();
                embedded[e.Key] = replacement;
                Host(replacement);
                if (shown == old)
                {
                    shown = replacement;
                    replacement.OnShow();
                    replacement.SetFocused(!inRail);
                }
                else
                {
                    replacement.Root.Hide();
                }
                return;
            }
        }

        public override void OnShow()
        {
            if (dirty)
            {
                ApplyPending(reloadFeed: true);
            }
            else
            {
                // Back from another screen (often a video just watched): History has changed.
                loadedAt.Remove("history");
                if (sections[current].Key == "history")
                {
                    ShowSection(current);
                }
                Feed?.RefreshProgress();
                Feed?.Wake();
                shown?.OnShow();
            }
            RefreshAvatar();
            UpdateFocus();
            StartPrewarm();
        }

        public override void OnHide()
        {
            Card.CancelPendingPreload();
            UiWork.Cancel(sectionWorkPump);
            pendingUnloads.Clear();
            pendingWakeView = null;
            pendingRefreshKey = null;
            pendingRefreshStale = false;
            if (openTimer != null)
            {
                openTimer.Stop();
                openTimer.Dispose();
                openTimer = null;
            }
            if (prewarmTimer != null)
            {
                prewarmTimer.Stop();
                prewarmTimer.Dispose();
                prewarmTimer = null;
            }
            if (sectionAnim != null)
            {
                sectionAnim.Stop();
                sectionAnim.Clear();
                feedHost.Position = new Position(0, 0);
                feedHost.Opacity = 1f;
                embedHost.Position = new Position(EmbedX, 0);
                embedHost.Opacity = 1f;
            }
            // Release focus on the active feed so DALi TextLabel marquee animations stop
            // driving RenderThread while another screen (e.g. PlayerScreen) is on top.
            Feed?.SetFocused(false);
            // Free GPU textures of all inactive cached tabs before another screen (e.g. 4K PlayerScreen) runs.
            foreach (View v in feeds.Values)
            {
                if (v != feedView && v is IFeedView fv)
                {
                    fv.UnloadAll();
                }
            }
            shown?.OnHide();
        }

        public override void OnResume()
        {
            UpdateFocus();
            shown?.OnResume();
        }

        public override void OnPause()
        {
            Feed?.SetFocused(false);
            shown?.OnPause();
        }

        // Registers a feed fetch started during app bootstrap so the first section load awaits it directly.
        public void SetInitialPrefetch(string key, Task<FeedPage> task, YouTube.AsyncScope scope)
        {
            prefetchedKey = key;
            prefetchedFeed = task;
            prefetchedScope = scope;
        }

        private void ClearPrefetch()
        {
            prefetchedKey = null;
            prefetchedFeed = null;
            if (prefetchedScope != null)
            {
                prefetchedScope.Dispose();
                prefetchedScope = null;
            }
        }

        private Func<string, Task<FeedPage>> WrapPrefetch(string key, Func<string, Task<FeedPage>> loader)
        {
            if (loader == null || prefetchedFeed == null || prefetchedKey != key)
            {
                return loader;
            }
            return c =>
            {
                if (string.IsNullOrEmpty(c) && prefetchedFeed != null && prefetchedKey == key)
                {
                    Task<FeedPage> t = prefetchedFeed;
                    prefetchedFeed = null;
                    prefetchedKey = null;
                    return t;
                }
                return loader(c);
            };
        }

        public override void OnDestroy()
        {
            ClearPrefetch();
            UiWork.Cancel(sectionWorkPump);
            pendingUnloads.Clear();
            pendingWakeView = null;
            if (sectionAnim != null)
            {
                sectionAnim.Stop();
                sectionAnim.Dispose();
                sectionAnim = null;
            }
            base.OnDestroy();
        }

        // Rebuilds what InvalidateRows asked for. reloadFeed: also refresh the feed on display.
        private void ApplyPending(bool reloadFeed)
        {
            if (!dirty)
            {
                return;
            }
            dirty = false;
            if (reloadFeed)
            {
                ResetScope();
                if (prefetchedFeed == null && prefetchedScope != null)
                {
                    ClearPrefetch();
                }
            }
            if (!Rebuild() && reloadFeed)
            {
                // Same entries, but their content changed (subscription, account): every feed is outdated.
                loadedAt.Clear();
                RefreshAvatar();
                if (sections[current].Embed == null)
                {
                    ShowSection(current);
                }
            }
        }

        private List<Section> BuildSections()
        {
            bool signedIn = YouTube.SignedIn();
            var list = new List<Section>
            {
                new Section
                {
                    Key = "home", Title = T("Home"), Icon = "home", Shelves = true, RefreshOnOpen = true,
                    Loader = signedIn ? WrapPrefetch("home", c => YouTube.Browse("FEwhat_to_watch", c, Scope)) : null,
                    EmptyText = T("Sign in to your account (Account menu) to see your recommendations, or use Search and the menu sections."),
                },
                new Section { Key = "search", Title = T("Search"), Icon = "search", Embed = () => new SearchScreen(App) },
                new Section
                {
                    Key = "subscriptions", Title = T("Subscriptions"), Icon = "subscriptions",
                    RefreshOnOpen = true,
                    Loader = signedIn ? (Func<string, Task<FeedPage>>)(c => YouTube.Browse("FEsubscriptions", c, Scope)) : null,
                    EmptyText = T("Sign in to your account (Account menu) to see the videos of your subscriptions."),
                },
                new Section
                {
                    Key = "history", Title = T("History"), Icon = "history",
                    Loader = signedIn ? (Func<string, Task<FeedPage>>)(c => YouTube.Browse("FEhistory", c, Scope)) : null,
                    EmptyText = T("Sign in to your account (Account menu) to see your history."),
                },
            };
            foreach (HomeRow row in App.Config.HomeRows)
            {
                if (!row.Visible)
                {
                    continue;
                }
                string query = row.Query;
                string key = "search:" + query;
                list.Add(new Section
                {
                    Key = key, Title = row.Title, Icon = row.Icon,
                    Loader = WrapPrefetch(key, c => YouTube.Search(query, c, Scope)),
                });
            }
            list.Add(new Section { Key = "account", Title = T("Account"), Icon = "set_account", Embed = () => new AccountScreen(App) });
            list.Add(new Section { Key = "settings", Title = T("Settings"), Icon = "settings", Embed = () => new SettingsScreen(App) });
            return list;
        }

        // Returns false when the sections are unchanged (nothing rebuilt).
        private bool Rebuild()
        {
            List<Section> next = BuildSections();
            var sig = new System.Text.StringBuilder();
            sig.Append(YouTube.ActiveAccountId()).Append('|')
               .Append(App.Config.Language).Append('|')
               .Append(App.Config.Region).Append('\n');
            foreach (Section s in next)
            {
                sig.Append(s.Key).Append('|').Append(s.Title).Append('|').Append(s.Icon).Append('|').Append(s.Loader != null).Append('\n');
            }
            if (rail != null && sig.ToString() == signature)
            {
                return false;
            }
            signature = sig.ToString();
            string currentKey = rail != null && current < sections.Count ? sections[current].Key : null;
            sections.Clear();
            sections.AddRange(next);

            // Hosted screens carry texts of the previous language / account: rebuilt when next opened.
            foreach (string key in new List<string>(embedded.Keys))
            {
                if (embedded[key] != shown)
                {
                    DropEmbedded(key);
                }
            }
            // Feeds too (signed in / out, language, section list): built again when opened.
            foreach (View v in feeds.Values)
            {
                feedHost.Remove(v);
                v.Dispose();
            }
            feeds.Clear();
            feedOrder.Clear();
            loadedAt.Clear();
            feedView = null;
            prewarmDone = false;

            if (rail != null)
            {
                Root.Remove(rail);
                rail.Dispose();
            }
            var entries = new List<Rail.Entry>();
            foreach (Section s in sections)
            {
                entries.Add(new Rail.Entry { Icon = s.Icon, Label = s.Title });
            }
            rail = new Rail(entries);
            Root.Add(rail);  // last: the expanded rail draws over the content
            embedHost.Position = new Position(EmbedX, 0);
            embedHost.Size = new Size(1920 - EmbedX, 1080);
            RefreshAvatar();

            int index = currentKey != null ? sections.FindIndex(s => s.Key == currentKey) : -1;
            if (index < 0)
            {
                // Signed out, Home has nothing: start on the first feed section instead.
                bool signedIn = sections[0].Loader != null;
                index = signedIn ? 0 : sections.FindIndex(s => s.Loader != null);
                index = Math.Max(0, index);
                inRail = !signedIn;
            }
            ShowSection(index);
            if (prefetchedFeed != null)
            {
                // Initial section did not consume the bootstrap prefetch: cancel and release it.
                ClearPrefetch();
            }
            if (!initialFeedNotified)
            {
                if (Feed != null && sections[index].Loader != null)
                {
                    Feed.InitialLoadFinished += NotifyInitialFeedLoaded;
                }
                else
                {
                    NotifyInitialFeedLoaded();
                }
            }
            return true;
        }

        private void NotifyInitialFeedLoaded()
        {
            if (initialFeedNotified)
            {
                return;
            }
            initialFeedNotified = true;
            InitialFeedLoaded?.Invoke();
        }

        private void Host(Screen screen)
        {
            embedHost.Position = new Position(EmbedX, 0);          // the interface may have just changed
            embedHost.Size = new Size(1920 - EmbedX, 1080);
            View r = screen.Root;
            r.WidthResizePolicy = ResizePolicyType.Fixed;
            r.HeightResizePolicy = ResizePolicyType.Fixed;
            r.Size = new Size(1920, 1080);
            r.ParentOrigin = Tizen.NUI.ParentOrigin.TopLeft;
            r.PivotPoint = Tizen.NUI.PivotPoint.TopLeft;
            r.PositionUsesPivotPoint = true;
            r.Scale = new Vector3(EmbedScale, EmbedScale, 1f);
            r.Position = new Position(0, (1080 - 1080 * EmbedScale) / 2);
            embedHost.Add(r);
        }

        private void ShowSection(int index)
        {
            using var _prof = Util.Prof.Scope("ui.Home.ShowSection");
            openTimer?.Stop();
            int prev = current;
            bool switched = index != prev;
            int dir = index >= prev ? 1 : -1;
            current = index;
            Section s = sections[index];
            rail.Select(index);
            if (s.Embed != null)
            {
                Screen screen = EmbeddedFor(s);
                header.Hide();
                ShowFeed(null);
                if (shown != screen)
                {
                    HideEmbedded();
                    shown = screen;
                    screen.Root.Show();
                    screen.OnShow();
                }
                if (switched)
                {
                    sectionAnim = Widgets.SlideFadeIn(embedHost, EmbedX, 0, 0, dir * 28, sectionAnim, 190);
                }
                else
                {
                    embedHost.Position = new Position(EmbedX, 0);
                    embedHost.Opacity = 1f;
                    embedHost.Show();
                }
                return;
            }
            HideEmbedded();
            embedHost.Hide();
            header.Show();
            header.Text = s.Title;
            bool built = feeds.ContainsKey(s.Key);
            View v = FeedFor(s);
            ShowFeed(v);
            if (switched)
            {
                sectionAnim = Widgets.SlideFadeIn(feedHost, 0, 0, 0, dir * 28, sectionAnim, 190);
            }
            if (built)
            {
                pendingRefreshKey = s.Key;
                TimeSpan maxAge = s.RefreshOnOpen ? RefreshCooldown : StaleAfter;
                pendingRefreshStale = !loadedAt.TryGetValue(s.Key, out DateTime at) || DateTime.Now - at > maxAge;
                if (pendingWakeView == null)
                {
                    pendingWakeView = v;
                    UiWork.Request(sectionWorkPump);
                }
            }
            else
            {
                pendingRefreshKey = null;
                pendingRefreshStale = false;
            }
        }

        private void ShowFeed(View v)
        {
            if (feedView == v)
            {
                return;
            }
            if (feedView != null)
            {
                Card.CancelPendingPreload();
                Feed.SetFocused(false);
                if (Feed is IFeedView prev && !pendingUnloads.Contains(prev))
                {
                    pendingUnloads.Add(prev);
                }
                feedView.Hide();
            }
            feedView = v;
            if (v != null)
            {
                if (v is IFeedView next)
                {
                    pendingUnloads.Remove(next);
                }
                v.Show();
                pendingWakeView = v;
                UiWork.Request(sectionWorkPump);
            }
            else
            {
                pendingWakeView = null;
                pendingRefreshKey = null;
                pendingRefreshStale = false;
                if (pendingUnloads.Count > 0)
                {
                    UiWork.Request(sectionWorkPump);
                }
            }
        }

        // Runs deferred section switch work across frames: wake/refresh the visible feed first,
        // then unload one hidden feed per tick so tab transitions never stall the UI thread.
        private bool PumpSectionWork()
        {
            if (pendingWakeView != null)
            {
                View v = pendingWakeView;
                string key = pendingRefreshKey;
                bool stale = pendingRefreshStale;
                pendingWakeView = null;
                pendingRefreshKey = null;
                pendingRefreshStale = false;
                if (v == feedView && v is IFeedView fv)
                {
                    fv.Wake();
                    if (key != null)
                    {
                        fv.RefreshProgress();
                        if (stale)
                        {
                            loadedAt[key] = DateTime.Now;
                            fv.Refresh();
                        }
                    }
                }
                return pendingUnloads.Count > 0;
            }
            if (pendingUnloads.Count > 0)
            {
                IFeedView old = pendingUnloads[0];
                pendingUnloads.RemoveAt(0);
                if (!ReferenceEquals(old, feedView))
                {
                    old.UnloadAll();
                }
                return pendingUnloads.Count > 0;
            }
            return false;
        }

        private void TouchFeedLru(string key)
        {
            feedOrder.Remove(key);
            feedOrder.Add(key);
            while (feeds.Count > MaxCachedFeeds)
            {
                string evict = null;
                foreach (string k in feedOrder)
                {
                    if (feeds.TryGetValue(k, out View fv) && fv != feedView)
                    {
                        evict = k;
                        break;
                    }
                }
                if (evict == null)
                {
                    break;
                }
                feedOrder.Remove(evict);
                View old = feeds[evict];
                feeds.Remove(evict);
                loadedAt.Remove(evict);
                if (old is IFeedView oldFeed)
                {
                    pendingUnloads.Remove(oldFeed);
                }
                if (pendingWakeView == old)
                {
                    pendingWakeView = null;
                }
                feedHost.Remove(old);
                old.Dispose();
            }
        }

        // The entry's feed view, built (hidden) and loading on first use.
        private View FeedFor(Section s)
        {
            if (feeds.TryGetValue(s.Key, out View v))
            {
                TouchFeedLru(s.Key);
                return v;
            }
            using var _prof = Util.Prof.Scope("ui.Home.FeedBuild");
            int shelfTop = GridTop - 20;
            bool rows = s.Loader != null && s.Shelves;
            if (rows)
            {
                var list = new ShelfList(1920 - ContentX, 1080 - shelfTop)
                {
                    Position = new Position(ContentX, shelfTop),
                    ScopeProvider = () => Scope,
                };
                list.Show(s.Loader);
                v = list;
            }
            else
            {
                var grid = new FeedGrid(1920 - ContentX, 1080 - GridTop) { Position = new Position(ContentX, GridTop) };
                grid.Show(s.Loader, s.EmptyText);
                v = grid;
            }
            v.Hide();
            feedHost.Add(v);
            feeds[s.Key] = v;
            loadedAt[s.Key] = DateTime.Now;
            TouchFeedLru(s.Key);
            return v;
        }

        private Screen EmbeddedFor(Section s)
        {
            if (!embedded.TryGetValue(s.Key, out Screen screen))
            {
                using var _prof = Util.Prof.Scope("ui.Home.Embed." + s.Key);
                screen = s.Embed();
                embedded[s.Key] = screen;
                Host(screen);
                screen.Root.Hide();
            }
            return screen;
        }

        // While the remote rests, builds one embedded screen (Search/Account/Settings) per tick; feeds are
        // loaded on demand so unvisited tabs do not consume memory or network at startup.
        private void StartPrewarm()
        {
            if (prewarmTimer != null || prewarmDone)
            {
                return;
            }
            prewarmTimer = new Timer(300);
            prewarmTimer.Tick += (sender, e) => UiGuard.Tick("HomeScreen.prewarm", () =>
            {
                if (!UiWork.IdleFor(PrewarmIdleMs))
                {
                    return true;
                }
                foreach (Section s in sections)
                {
                    if (s.Embed != null && !embedded.ContainsKey(s.Key))
                    {
                        EmbeddedFor(s);
                        return true;
                    }
                }
                prewarmDone = true;
                return false;
            });
            prewarmTimer.Start();
        }

        private void HideEmbedded()
        {
            if (shown != null)
            {
                shown.SetFocused(false);
                shown.OnHide();
                shown.Root.Hide();
                shown = null;
            }
        }

        // The rail's entry opens once the focus rests on it.
        private void ScheduleOpen()
        {
            if (openTimer != null)
            {
                openTimer.Stop();
                openTimer.Dispose();
                openTimer = null;
            }
            openTimer = new Timer(OpenDelayMs);
            openTimer.Tick += (s, e) => UiGuard.Tick("HomeScreen.open", () =>
            {
                if (inRail && rail.Index != current)
                {
                    ShowSection(rail.Index);
                    UpdateFocus();
                }
                return false;
            });
            openTimer.Start();
        }

        // Something to move to beside the rail.
        private bool ContentFocusable()
        {
            Section s = sections[current];
            if (s.Embed != null)
            {
                return true;
            }
            return Feed != null && Feed.Count > 0;
        }

        private void UpdateFocus()
        {
            rail.SetFocused(inRail && !avatarFocused);
            rail.SetAvatarFocused(inRail && avatarFocused);
            Feed?.SetFocused(!inRail && shown == null);
            shown?.SetFocused(!inRail);
            bool inFeed = !inRail && shown == null && Feed != null;
            string nextCounter = inFeed ? Feed.PositionText : "";
            if (nextCounter != lastCounterText)
            {
                lastCounterText = nextCounter;
                counterLabel.Text = nextCounter;
            }
            bool showHint = shown == null;
            if (showHint != hintShown)
            {
                hintShown = showHint;
                Widgets.SetVisible(hintLabel, showHint);
            }
            if (showHint)
            {
                string nextHint = inRail
                    ? T("▲▼ sections    ▶ / OK open    Back quit")
                    : T("OK play    Menu options    Back top / rail");
                if (nextHint != lastHintText)
                {
                    lastHintText = nextHint;
                    hintLabel.Text = nextHint;
                }
            }
        }

        // Shows the active account's photo on the top-left avatar (default icon when signed out).
        private void RefreshAvatar()
        {
            ProfileAccount active = YouTube.Accounts().Find(a => a.Active);
            rail?.SetAvatar(active?.Photo);
        }

        // OK on the avatar: cycle to the next signed-in account and reload; with fewer than two accounts, open
        // the Account screen instead (to add or manage one).
        private void CycleAccount()
        {
            List<ProfileAccount> accts = YouTube.Accounts();
            if (accts.Count < 2)
            {
                int ai = sections.FindIndex(s => s.Key == "account");
                if (ai >= 0)
                {
                    avatarFocused = false;
                    ShowSection(ai);
                    inRail = ContentFocusable() ? false : inRail;
                }
                return;
            }
            int idx = accts.FindIndex(a => a.Active);
            ProfileAccount next = accts[(idx + 1) % accts.Count];
            if (YouTube.SwitchAccount(next.Id))
            {
                CommentsPanel.ClearAccountCache();
                rail.SetAvatar(next.Photo);
                InvalidateRows();
                ApplyPending(reloadFeed: true);
            }
        }

        public override bool OnKey(string key)
        {
            bool back = key == "XF86Back" || key == "Escape";
            if (inRail)
            {
                if (avatarFocused)
                {
                    switch (key)
                    {
                        case "Down":
                            avatarFocused = false;   // back down to the first rail entry
                            break;
                        case "Right":
                        case "Return":
                            CycleAccount();
                            break;
                        default:
                            if (back || key == "Left")
                            {
                                avatarFocused = false;
                            }
                            else
                            {
                                return true;
                            }
                            break;
                    }
                    UpdateFocus();
                    return true;
                }
                switch (key)
                {
                    case "Up":
                        if (rail.Index == 0)
                        {
                            avatarFocused = true;   // above the first entry sits the profile avatar
                        }
                        else
                        {
                            rail.Move(-1);
                            ScheduleOpen();
                        }
                        break;
                    case "Down":
                        rail.Move(1);
                        ScheduleOpen();
                        break;
                    case "Right":
                    case "Return":
                        if (rail.Index != current)
                        {
                            ShowSection(rail.Index);
                        }
                        if (ContentFocusable())
                        {
                            inRail = false;
                        }
                        break;
                    default:
                        if (back)
                        {
                            return false;   // asks to quit the app
                        }
                        return true;
                }
                UpdateFocus();
                return true;
            }

            if (shown != null)
            {
                // A hosted screen: Back / Left it does not use bring the focus back to the rail.
                if (!shown.OnKey(key) && (back || key == "Left"))
                {
                    inRail = true;
                }
                ApplyPending(reloadFeed: false);
            }
            else if (back)
            {
                if (Feed == null || !Feed.ScrollToTop())
                {
                    inRail = true;
                }
            }
            else if (key == "Return")
            {
                VideoItem item = Feed?.FocusedItem;
                if (item != null)
                {
                    using (Util.Prof.Scope("ui.Home.Play"))
                    {
                        App.Play(item);
                    }
                }
                return true;
            }
            else if (App.IsCardMenuKey(key))
            {
                VideoItem item = Feed?.FocusedItem;
                if (item != null)
                {
                    App.OpenCardMenu(item, () => Feed?.RefreshProgress());
                }
                return true;
            }
            else if (Feed != null && !Feed.Move(key) && key == "Left")
            {
                inRail = true;
            }
            UpdateFocus();
            return true;
        }
    }
}

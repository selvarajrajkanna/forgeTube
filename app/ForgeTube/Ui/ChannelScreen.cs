using System;
using System.Threading.Tasks;
using ForgeTube.Data;
using Tizen.NUI;
using Tizen.NUI.BaseComponents;
using static ForgeTube.I18n;

namespace ForgeTube.Ui
{
    // A channel: header (avatar, name, info icon, subscribers, subscribe button) above a grid of its videos,
    // newest first. Up from the grid's first row reaches the header (info icon / subscribe button).
    public class ChannelScreen : Screen
    {
        private const int GridTop = 210;
        private const int NameX = 230;
        private const int MaxNameWidth = 1180;
        private const int InfoBtnSize = 48;

        private enum FocusArea { Grid, Info, Subscribe, InfoPanel }

        private readonly string channelId;
        private readonly ImageView banner;
        private readonly ImageView avatar;
        private readonly TextLabel nameLabel, subsLabel, counterLabel, hintLabel;
        private readonly View infoButton;
        private readonly ImageView infoIcon;
        private Animation infoScaleAnim;
        private readonly Widgets.PillButton subscribeButton;
        private readonly FeedGrid grid;
        private ChannelInfoPanel infoPanel;
        private ChannelAbout cachedAbout;
        private bool aboutLoading;
        private readonly bool signedIn;
        private int subscribed;    // 1 / 0 / -1 unknown
        private FocusArea focusArea = FocusArea.Grid;
        private bool busy;
        private bool loaded;
        private bool avatarLoaded;
        private bool bannerLoaded;
        private string bannerUrl;
        private string lastCounterText = "";

        public ChannelScreen(App app, string channelId, string name, string avatarUrl, int subscribed) : base(app)
        {
            this.channelId = channelId;
            this.subscribed = subscribed;
            signedIn = YouTube.SignedIn();
            Root.BackgroundColor = Theme.Background;

            banner = new ImageView
            {
                Size = new Size(1920, GridTop),
                Position = new Position(0, 0),
                Opacity = 0.42f,
            };
            banner.Hide();
            Root.Add(banner);
            var bannerScrim = new ImageView
            {
                ResourceUrl = Theme.Image("scrim_bottom"),
                Size = new Size(1920, GridTop),
                Position = new Position(0, 0),
            };
            Root.Add(bannerScrim);

            var avatarBack = Widgets.Rounded(Theme.Surface, 120, 120, 60);
            avatarBack.Position = new Position(80, 50);
            Root.Add(avatarBack);
            avatar = Widgets.Round(new ImageView { Size = new Size(120, 120), Position = new Position(80, 50) }, 60);
            if (!string.IsNullOrEmpty(avatarUrl))
            {
                avatarLoaded = true;
                Widgets.RoundedImage(avatar, avatarUrl, 60, 120, 120);
            }
            Root.Add(avatar);
            nameLabel = Widgets.Label(name ?? "", Theme.TitleSize + 10, Theme.Text, MaxNameWidth, 64);
            nameLabel.Position = new Position(NameX, 58);
            Root.Add(nameLabel);

            infoButton = new View
            {
                Size = new Size(InfoBtnSize, InfoBtnSize),
                Position = new Position(NameX + 120, 66),
                BackgroundColor = Theme.SurfaceHigh,
                PivotPoint = Tizen.NUI.PivotPoint.Center,
                PositionUsesPivotPoint = false,
            };
            Widgets.Round(infoButton, InfoBtnSize / 2f);
            infoIcon = Widgets.Icon("info_outline", 28);
            infoIcon.Position = new Position((InfoBtnSize - 28) / 2, (InfoBtnSize - 28) / 2);
            infoButton.Add(infoIcon);
            Root.Add(infoButton);
            LayoutHeader();

            subsLabel = Widgets.Label("", Theme.BodySize + 2, Theme.TextDim, 1180, 40);
            subsLabel.Position = new Position(232, 126);
            Root.Add(subsLabel);

            subscribeButton = new Widgets.PillButton("", null, 300, 76);
            subscribeButton.Position = new Position(1540, 72);
            Widgets.SetVisible(subscribeButton, signedIn);
            Root.Add(subscribeButton);

            grid = new FeedGrid(1920 - 60, 1080 - GridTop - 36) { Position = new Position(30, GridTop) };
            Root.Add(grid);

            counterLabel = Widgets.Label("", Theme.SmallSize, Theme.TextDim, 200, 32);
            counterLabel.HorizontalAlignment = HorizontalAlignment.End;
            counterLabel.Position = new Position(1660, 174);
            Root.Add(counterLabel);

            hintLabel = Widgets.Label(T("OK play    Menu options    Back top / leave"), Theme.SmallSize - 1, Theme.TextMuted, 1760, 30);
            hintLabel.Position = new Position(80, 1044);
            Root.Add(hintLabel);

            grid.Show(LoadPage, T("No videos"));
            RefreshFocus();
        }

        private void LayoutHeader()
        {
            string title = nameLabel.Text ?? "";
            int est = (int)Math.Ceiling(Widgets.EstimateTextWidth(title, Theme.TitleSize + 10) * 1.15f) + 16;
            int width = Math.Max(80, Math.Min(MaxNameWidth, est));
            nameLabel.SizeWidth = width;
            infoButton.Position = new Position(NameX + width + 16, 66);
        }

        // The first page also carries the channel header.
        private async Task<FeedPage> LoadPage(string continuation)
        {
            FeedPage page = await YouTube.Channel(channelId, continuation, Scope);
            if (IsDisposed)
            {
                return page;
            }
            if (page.Error == null && string.IsNullOrEmpty(continuation))
            {
                if (page.Title.Length > 0)
                {
                    nameLabel.Text = page.Title;
                    LayoutHeader();
                }
                if (page.Avatar.Length > 0 && !avatarLoaded)
                {
                    avatarLoaded = true;
                    Widgets.RoundedImage(avatar, page.Avatar, 60, 120, 120);
                }
                if (!string.IsNullOrEmpty(page.Banner) && !bannerLoaded)
                {
                    bannerLoaded = true;
                    bannerUrl = page.Banner;
                    Widgets.RoundedImage(banner, bannerUrl, 0, 1920, GridTop);
                    banner.Show();
                }
                subsLabel.Text = page.Subscribers;
                if (!loaded)
                {
                    loaded = true;
                    grid.SetFocused(focusArea == FocusArea.Grid);
                }
                UpdateCounter();
            }
            return page;
        }

        private void UpdateCounter()
        {
            string next = focusArea == FocusArea.Grid ? grid.PositionText : "";
            if (next != lastCounterText)
            {
                lastCounterText = next;
                counterLabel.Text = next;
            }
        }

        private void RefreshFocus()
        {
            bool infoFocused = focusArea == FocusArea.Info;
            infoButton.BackgroundColor = infoFocused ? Theme.CardInfoFocused : Theme.SurfaceHigh;
            infoIcon.Color = infoFocused ? new Color(0.16f, 0.16f, 0.16f, 1f) : Color.White;
            Widgets.Round(infoButton, infoFocused ? Theme.ButtonSquircleRadius : InfoBtnSize / 2f);
            if (infoScaleAnim == null)
            {
                infoScaleAnim = new Animation(165);
            }
            else
            {
                infoScaleAnim.Stop();
                infoScaleAnim.Clear();
            }
            infoScaleAnim.AnimateTo(infoButton, "Scale", infoFocused ? new Vector3(1.12f, 1.12f, 1f) : Vector3.One, Widgets.ExpressiveSpring);
            infoScaleAnim.Play();

            bool subFocused = focusArea == FocusArea.Subscribe;
            subscribeButton.Text = subscribed == 1 ? T("Subscribed") : T("Subscribe");
            subscribeButton.SetFocused(subFocused);
            if (!subFocused)
            {
                // Unfocused: YouTube's red "Subscribe", grey once subscribed.
                subscribeButton.BackgroundColor = subscribed == 1 ? Theme.SurfaceHigh : Theme.Accent;
            }
            grid.SetFocused(focusArea == FocusArea.Grid);
            UpdateCounter();
        }

        private void EnsureInfoPanel()
        {
            if (infoPanel != null)
            {
                return;
            }
            infoPanel = new ChannelInfoPanel();
            Root.Add(infoPanel);
        }

        private void OpenInfoPanel()
        {
            EnsureInfoPanel();
            focusArea = FocusArea.InfoPanel;
            RefreshFocus();
            if (cachedAbout != null)
            {
                infoPanel.ShowAbout(cachedAbout, nameLabel.Text);
                return;
            }
            infoPanel.ShowLoading(nameLabel.Text);
            if (!aboutLoading)
            {
                UiGuard.Fire("ChannelScreen.LoadAbout", LoadAbout);
            }
        }

        private async Task LoadAbout()
        {
            aboutLoading = true;
            ChannelAbout about = await YouTube.ChannelAbout(channelId, Scope);
            aboutLoading = false;
            if (IsDisposed)
            {
                return;
            }
            if (about.Error != null)
            {
                if (focusArea == FocusArea.InfoPanel && infoPanel != null)
                {
                    infoPanel.ShowError(nameLabel.Text, about.Error);
                }
                return;
            }
            cachedAbout = about;
            if (focusArea == FocusArea.InfoPanel && infoPanel != null)
            {
                infoPanel.ShowAbout(cachedAbout, nameLabel.Text);
            }
        }

        private async Task ToggleSubscription()
        {
            if (busy)
            {
                return;
            }
            busy = true;
            bool subscribe = subscribed != 1;
            string error = await YouTube.Subscribe(channelId, subscribe, Scope);
            busy = false;
            if (IsDisposed)
            {
                return;
            }
            if (error == null)
            {
                subscribed = subscribe ? 1 : 0;
                App.Home.InvalidateRows();   // the Subscriptions feed changed
            }
            else
            {
                subsLabel.Text = T("Failed: {0}", error);
            }
            RefreshFocus();
        }

        public override void OnShow()
        {
            if (!string.IsNullOrEmpty(bannerUrl) && !bannerLoaded)
            {
                bannerLoaded = true;
                Widgets.RoundedImage(banner, bannerUrl, 0, 1920, GridTop);
                banner.Show();
            }
            grid.RefreshProgress();
            grid.Wake();
            RefreshFocus();
        }

        public override void OnHide()
        {
            grid.SetFocused(false);
            if (bannerLoaded)
            {
                bannerLoaded = false;
                banner.ResourceUrl = "";
                banner.Hide();
            }
            grid.UnloadAll();
        }

        public override void OnPause()
        {
            grid.SetFocused(false);
        }

        public override void OnResume()
        {
            RefreshFocus();
        }

        public override void OnDestroy()
        {
            base.OnDestroy();
            if (infoScaleAnim != null)
            {
                infoScaleAnim.Stop();
                infoScaleAnim.Dispose();
                infoScaleAnim = null;
            }
            infoPanel?.Dispose();
            infoPanel = null;
            grid.Dispose();
        }

        public override bool OnKey(string key)
        {
            if (focusArea == FocusArea.InfoPanel)
            {
                if (infoPanel == null || !infoPanel.HandleKey(key))
                {
                    focusArea = FocusArea.Info;
                    RefreshFocus();
                }
                return true;
            }
            if (key == "XF86Back" || key == "Escape")
            {
                if (focusArea == FocusArea.Info || focusArea == FocusArea.Subscribe)
                {
                    if (grid.Count > 0)
                    {
                        focusArea = FocusArea.Grid;
                        RefreshFocus();
                        return true;
                    }
                    return false;
                }
                if (grid.ScrollToTop())
                {
                    UpdateCounter();
                    return true;
                }
                return false;
            }
            if (focusArea == FocusArea.Info)
            {
                if (key == "Return")
                {
                    OpenInfoPanel();
                }
                else if (key == "Right" && signedIn)
                {
                    focusArea = FocusArea.Subscribe;
                    RefreshFocus();
                }
                else if (key == "Down" && grid.Count > 0)
                {
                    focusArea = FocusArea.Grid;
                    RefreshFocus();
                }
                return true;
            }
            if (focusArea == FocusArea.Subscribe)
            {
                if (key == "Return")
                {
                    UiGuard.Fire("ChannelScreen.ToggleSubscription", ToggleSubscription);
                }
                else if (key == "Left")
                {
                    focusArea = FocusArea.Info;
                    RefreshFocus();
                }
                else if (key == "Down" && grid.Count > 0)
                {
                    focusArea = FocusArea.Grid;
                    RefreshFocus();
                }
                return true;
            }
            if (key == "Return")
            {
                if (grid.FocusedItem != null)
                {
                    App.Play(grid.FocusedItem);
                }
                return true;
            }
            if (App.IsCardMenuKey(key) && grid.FocusedItem != null)
            {
                App.OpenCardMenu(grid.FocusedItem, () => grid.RefreshProgress());
                return true;
            }
            if (!grid.Move(key) && key == "Up")
            {
                focusArea = FocusArea.Info;
                RefreshFocus();
            }
            else
            {
                UpdateCounter();
            }
            return true;
        }
    }
}

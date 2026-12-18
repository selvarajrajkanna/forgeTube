using System.Collections.Generic;
using Tizen.NUI;
using Tizen.NUI.BaseComponents;

namespace ForgeTube.Ui
{
    // Navigation rail: a panel that shows icons only while the content has focus, icons + labels while the
    // rail has focus.
    public class Rail : View
    {
        public struct Entry
        {
            public string Icon, Label;
        }

        private const int ItemHeight = 84;
        private const int Top = 150;
        private const int VisibleItems = 11;       // beyond this the list scrolls with the focus
        private const int IconSize = 40;

        private readonly List<View> items = new List<View>();
        private readonly List<TextLabel> labels = new List<TextLabel>();
        private readonly View panel;
        private readonly View list;
        private readonly View slider;
        private ImageView avatar;    // active account photo, top-left; focusable to switch profile
        private string currentAvatarUrl;
        private View avatarRing;     // focus highlight around the avatar
        private Animation scroll;
        private Animation sliderAnim;
        private int index;
        private bool focused;
        private Animation widen;
        private int drawnIndex = -1;
        private bool drawnFocused;

        public int Index => index;

        public Rail(IList<Entry> entries)
        {
            Size = new Size(Theme.RailExpandedWidth, 1080);

            panel = new View { Size = new Size(Theme.RailWidth, 1080), BackgroundColor = Theme.Background };
            Add(panel);
            // The top-left profile avatar (falls back to a person icon when signed out / no photo).
            // Focusable: the home screen moves focus here from the top rail entry, and OK cycles accounts.
            avatarRing = new ImageView { ResourceUrl = Theme.Image("circle_mask"), Color = Theme.Accent,
                                         Size = new Size(76, 76), Position = new Position(17, 38) };
            avatarRing.Hide();
            Add(avatarRing);
            avatar = new ImageView { Size = new Size(64, 64), Position = new Position(23, 44) };
            Add(avatar);
            currentAvatarUrl = Theme.Icon("person");
            Widgets.RoundedImage(avatar, currentAvatarUrl, 32, 64, 64);

            var clip = new View { Position = new Position(0, Top), Size = new Size(Theme.RailExpandedWidth, 1080 - Top),
                                  ClippingMode = ClippingModeType.ClipToBoundingBox };
            Add(clip);
            list = new View { Size = new Size(Theme.RailExpandedWidth, 2000) };
            clip.Add(list);

            slider = Widgets.Rounded(Theme.SurfaceHigh, Theme.RailWidth - 28, ItemHeight - 12, (ItemHeight - 12) / 2f);
            slider.Position = new Position(14, 0);
            list.Add(slider);

            for (int i = 0; i < entries.Count; i++)
            {
                var item = new View
                {
                    Position = new Position(14, i * ItemHeight),
                    Size = new Size(Theme.RailWidth - 28, ItemHeight - 12),
                };
                Widgets.Round(item, (ItemHeight - 12) / 2);
                var icon = new ImageView { ResourceUrl = Theme.Icon(entries[i].Icon), Size = new Size(IconSize, IconSize),
                                           Position = new Position(21, (ItemHeight - 12 - IconSize) / 2) };
                item.Add(icon);
                var label = Widgets.Label(entries[i].Label, Theme.BodySize + 2, Theme.Text, 220, ItemHeight - 12);
                label.VerticalAlignment = VerticalAlignment.Center;
                label.Position = new Position(80, 0);
                label.Opacity = 0f;
                label.Hide();
                item.Add(label);
                list.Add(item);
                items.Add(item);
                labels.Add(label);
            }
            Refresh();
        }

        // The active account's avatar (empty -> default person icon).
        public void SetAvatar(string photo)
        {
            if (avatar != null)
            {
                string url = string.IsNullOrEmpty(photo) ? Theme.Icon("person") : photo;
                if (url == currentAvatarUrl)
                {
                    return;
                }
                currentAvatarUrl = url;
                Widgets.RoundedImage(avatar, url, 32, 64, 64);
            }
        }

        public void SetAvatarFocused(bool value)
        {
            if (avatarRing != null)
            {
                Widgets.SetVisible(avatarRing, value);
            }
        }

        public void SetFocused(bool value)
        {
            if (focused == value)
            {
                return;   // asked on every key press: only a change needs animating
            }
            focused = value;
            if (widen == null)
            {
                widen = new Animation(210);
            }
            else
            {
                widen.Stop();
                widen.Clear();
            }
            float w = value ? Theme.RailExpandedWidth : Theme.RailWidth;
            widen.AnimateTo(panel, "SizeWidth", w, Widgets.ExpressiveSoft);
            widen.AnimateTo(slider, "SizeWidth", w - 28, Widgets.ExpressiveSoft);
            Widgets.Round(slider, value ? 20f : (ItemHeight - 12) / 2f);
            foreach (View item in items)
            {
                widen.AnimateTo(item, "SizeWidth", w - 28, Widgets.ExpressiveSoft);
            }
            foreach (TextLabel l in labels)
            {
                if (value)
                {
                    l.PositionX = 68f;
                    l.Opacity = 0f;
                    l.Show();
                    widen.AnimateTo(l, "PositionX", 80f, Widgets.ExpressiveSoft);
                    widen.AnimateTo(l, "Opacity", 1f, Widgets.ExpressiveSoft);
                }
                else
                {
                    l.Hide();
                    l.Opacity = 0f;
                }
            }
            widen.Play();
            panel.BackgroundColor = value ? Theme.Surface : Theme.Background;
            Refresh();
        }

        protected override void Dispose(DisposeTypes type)
        {
            if (widen != null) { widen.Stop(); widen.Dispose(); widen = null; }
            if (scroll != null) { scroll.Stop(); scroll.Dispose(); scroll = null; }
            if (sliderAnim != null) { sliderAnim.Stop(); sliderAnim.Dispose(); sliderAnim = null; }
            base.Dispose(type);
        }

        public void Move(int delta)
        {
            index = System.Math.Max(0, System.Math.Min(items.Count - 1, index + delta));
            Refresh();
        }

        public void Select(int i)
        {
            index = i;
            Refresh();
        }

        private void Refresh()
        {
            if (index == drawnIndex && focused == drawnFocused)
            {
                return;   // nothing it draws has changed
            }
            bool firstDraw = drawnIndex < 0;
            drawnIndex = index;
            drawnFocused = focused;
            int first = System.Math.Max(0, index - VisibleItems + 2);
            scroll = Widgets.Slide(list, 0, -first * ItemHeight, scroll);
            slider.BackgroundColor = focused ? Theme.Accent : Theme.SurfaceHigh;
            float pillY = index * ItemHeight;
            if (firstDraw)
            {
                slider.PositionY = pillY;
            }
            else
            {
                sliderAnim = Widgets.SlideY(slider, pillY, sliderAnim, 175, Widgets.ExpressiveSpring);
            }
            for (int i = 0; i < labels.Count; i++)
            {
                if (i == index)
                {
                    Widgets.Bold(labels[i]);
                }
                else
                {
                    Widgets.Regular(labels[i]);
                }
            }
        }
    }
}

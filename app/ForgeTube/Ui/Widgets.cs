using System;
using System.Collections.Generic;
using Tizen.NUI;
using Tizen.NUI.BaseComponents;

namespace ForgeTube.Ui
{
    public static class Widgets
    {
        public static TextLabel Label(string text, float pixelSize, Color color, int width = 0, int height = 0)
        {
            var label = new TextLabel(text)
            {
                TextColor = color,
                PixelSize = pixelSize,
                Ellipsis = true,
            };
            if (width > 0)
            {
                label.Size = new Size(width, height > 0 ? height : pixelSize * 1.5f);
            }
            else
            {
                // Fits its text (badges, toasts): the default up to API 8, but later TizenFX stretch it to the parent.
                label.WidthResizePolicy = ResizePolicyType.UseNaturalSize;
                label.HeightResizePolicy = ResizePolicyType.UseNaturalSize;
            }
            return label;
        }

        private static readonly PropertyMap BoldStyle = CreateWeightStyle("bold");
        private static readonly PropertyMap RegularStyle = CreateWeightStyle("regular");

        private static PropertyMap CreateWeightStyle(string weightName)
        {
            var style = new PropertyMap();
            using (var weight = new PropertyValue(weightName))
            {
                style.Add("weight", weight);
            }
            return style;
        }

        public static TextLabel Bold(TextLabel label)
        {
            label.FontStyle = BoldStyle;
            return label;
        }

        public static TextLabel Regular(TextLabel label)
        {
            label.FontStyle = RegularStyle;
            return label;
        }

        private static readonly Dictionary<float, Vector4> UniformRadiusCache = new Dictionary<float, Vector4>(16);
        private static readonly Dictionary<float, Vector4> BottomRadiusCache = new Dictionary<float, Vector4>(8);

        private static Vector4 GetUniformRadius(float radius)
        {
            if (!UniformRadiusCache.TryGetValue(radius, out Vector4 v))
            {
                v = new Vector4(radius, radius, radius, radius);
                UniformRadiusCache[radius] = v;
            }
            return v;
        }

        private static Vector4 GetBottomRadius(float radius)
        {
            if (!BottomRadiusCache.TryGetValue(radius, out Vector4 v))
            {
                v = new Vector4(0f, 0f, radius, radius);
                BottomRadiusCache[radius] = v;
            }
            return v;
        }

        public static T Round<T>(T view, float radius) where T : View
        {
            if (radius > 0f)
            {
                view.CornerRadius = GetUniformRadius(radius);
            }
            return view;
        }

        public static T RoundBottom<T>(T view, float radius) where T : View
        {
            if (radius > 0f)
            {
                view.CornerRadius = GetBottomRadius(radius);
            }
            return view;
        }

        // A rounded image using GPU CornerRadius (Tizen 10+) and optional decode-size capping
        // so oversized thumbnails are not decoded at full resolution in RAM.
        public static void RoundedImage(ImageView iv, string url, float radius, int desiredWidth = 0, int desiredHeight = 0)
        {
            Round(iv, radius);
            if (desiredWidth > 0 && desiredHeight > 0 && !string.IsNullOrEmpty(url))
            {
                using (var map = new PropertyMap())
                using (var typeVal = new PropertyValue((int)Visual.Type.Image))
                using (var urlVal = new PropertyValue(url))
                using (var wVal = new PropertyValue(desiredWidth))
                using (var hVal = new PropertyValue(desiredHeight))
                {
                    map.Add((int)Visual.Property.Type, typeVal);
                    map.Add((int)ImageVisualProperty.URL, urlVal);
                    map.Add((int)ImageVisualProperty.DesiredWidth, wVal);
                    map.Add((int)ImageVisualProperty.DesiredHeight, hVal);
                    iv.Image = map;
                }
            }
            else
            {
                iv.ResourceUrl = url ?? "";
            }
        }

        // Material 3 cubic-bezier curves: GPU-composited on DALi's render thread at 60 fps.
        public static readonly AlphaFunction EaseOut = new AlphaFunction(new Vector2(0.22f, 1.0f), new Vector2(0.36f, 1.0f));
        public static readonly AlphaFunction ExpressiveSpring = new AlphaFunction(new Vector2(0.22f, 1.30f), new Vector2(0.36f, 1.0f));
        public static readonly AlphaFunction ExpressiveSoft = new AlphaFunction(new Vector2(0.22f, 1.14f), new Vector2(0.36f, 1.0f));

        public static View Box(Color color, int width, int height)
        {
            return new View { BackgroundColor = color, Size = new Size(width, height) };
        }

        // Lightweight native GPU-rounded skeleton card matching the 3-line Card layout (zero text shaping or images).
        public static View SkeletonCard(int width)
        {
            int thumbH = Theme.ThumbHeight(width);
            var root = new View { Size = new Size(width, Theme.CardHeight(width)) };
            root.Add(Rounded(Theme.Surface, width, thumbH + Theme.CardRadius, Theme.CardRadius));

            var info = new View
            {
                Position = new Position(0, thumbH),
                Size = new Size(width, Theme.CardInfoHeight),
                BackgroundColor = Theme.CardInfo,
            };
            RoundBottom(info, Theme.CardRadius);
            root.Add(info);

            // Line 1: title bar
            var line1 = Rounded(Theme.SurfaceHigh, width - 32, 18, 6);
            line1.Position = new Position(12, 14);
            info.Add(line1);

            // Line 2: views & upload date bar
            var line2 = Rounded(Theme.Surface, (width - 32) * 55 / 100, 13, 6);
            line2.Position = new Position(12, 47);
            info.Add(line2);

            // Line 3: circular channel avatar + channel name bar
            var avatar = Rounded(Theme.SurfaceHigh, 20, 20, 10);
            avatar.Position = new Position(12, 74);
            info.Add(avatar);

            var line3 = Rounded(Theme.Surface, (width - 56) * 50 / 100, 13, 6);
            line3.Position = new Position(38, 78);
            info.Add(line3);
            return root;
        }

        // Single GPU-only breathing opacity pulse for loading skeleton containers.
        public static Animation Pulse(View view)
        {
            var anim = new Animation(1200) { Looping = true };
            var ease = new AlphaFunction(AlphaFunction.BuiltinFunctions.EaseInOut);
            anim.AnimateTo(view, "Opacity", 0.52f, 0, 600, ease);
            anim.AnimateTo(view, "Opacity", 1f, 600, 1200, ease);
            anim.Play();
            return anim;
        }

        public static void SetVisible(View view, bool visible)
        {
            if (visible)
            {
                view.Show();
            }
            else
            {
                view.Hide();
            }
        }

        // Loading spinner: a ring of dots with a fading tail, rotating forever. Returns the ring (centre
        // it with Position) and its animation (Stop/Play with the ring's visibility).
        public static View Spinner(int size, Color color, out Animation spin)
        {
            var ring = new View { Size = new Size(size, size), PivotPoint = Tizen.NUI.PivotPoint.Center, PositionUsesPivotPoint = true };
            const int Dots = 10;
            int dot = size / 7;
            float r = size / 2f - dot;
            for (int i = 0; i < Dots; i++)
            {
                double a = 2 * System.Math.PI * i / Dots;
                var d = new View
                {
                    Size = new Size(dot, dot),
                    BackgroundColor = new Color(color.R, color.G, color.B, 0.15f + 0.85f * i / (Dots - 1)),
                    Position = new Position(size / 2f + r * (float)System.Math.Cos(a) - dot / 2f,
                                            size / 2f + r * (float)System.Math.Sin(a) - dot / 2f),
                    PositionUsesPivotPoint = false,
                };
                Round(d, dot / 2f);
                ring.Add(d);
            }
            spin = new Animation(900) { Looping = true };
            spin.AnimateBy(ring, "Orientation", new Rotation(new Radian(new Degree(360f)), PositionAxis.Z));
            spin.Play();
            return ring;
        }

        public static ImageView Icon(string name, int size)
        {
            return new ImageView { ResourceUrl = Theme.Icon(name), Size = new Size(size, size) };
        }

        public static View Rounded(Color color, int width, int height, float radius)
        {
            var v = new View { Size = new Size(width, height), BackgroundColor = color };
            return Round(v, radius);
        }

        // On/off switch (settings rows). Update with SetSwitch.
        public static View Switch(bool on)
        {
            var track = Rounded(Theme.SurfaceHigh, 72, 40, 20);
            var knob = Rounded(Theme.Text, 30, 30, 15);
            knob.Position = new Position(5, 5);
            track.Add(knob);
            SetSwitch(track, on);
            return track;
        }

        public static void SetSwitch(View track, bool on)
        {
            track.BackgroundColor = on ? Theme.Accent : new Color(0.45f, 0.45f, 0.45f, 1f);
            track.GetChildAt(0).PositionX = on ? 37 : 5;
        }

        public static Animation SetSwitch(View track, bool on, Animation previous)
        {
            track.BackgroundColor = on ? Theme.Accent : new Color(0.45f, 0.45f, 0.45f, 1f);
            return SlideX(track.GetChildAt(0), on ? 37f : 5f, previous, 170, ExpressiveSpring);
        }

        // Pill button (icon + text) with a focused look, as used by the account screen and player overlays.
        public class PillButton : View
        {
            private readonly TextLabel label;
            private readonly ImageView icon;
            private readonly float baseRadius;
            private Animation focusAnim;

            public PillButton(string text, string iconName, int width, int height = 76)
            {
                baseRadius = height / 2f;
                Size = new Size(width, height);
                Round(this, baseRadius);
                int x = 34;
                if (iconName != null)
                {
                    icon = Icon(iconName, 40);
                    icon.Position = new Position(28, (height - 40) / 2);
                    Add(icon);
                    x = 80;
                }
                label = Label(text, Theme.BodySize + 2, Theme.Text, width - x - 24, height);
                label.VerticalAlignment = VerticalAlignment.Center;
                label.Position = new Position(x, 0);
                Add(label);
                SetFocused(false);
            }

            public string Text
            {
                get => label.Text;
                set => label.Text = value;
            }

            public void SetFocused(bool focused)
            {
                BackgroundColor = focused ? Theme.CardInfoFocused : Theme.SurfaceHigh;
                label.TextColor = focused ? Theme.CardTextFocused : Theme.Text;
                if (focused) Bold(label); else Regular(label);
                if (icon != null)
                {
                    // White icons on the light focused pill: darken them through the mix colour.
                    icon.Color = focused ? new Color(0.16f, 0.16f, 0.16f, 1f) : Color.White;
                }
                Round(this, focused ? Math.Min(baseRadius, 22f) : baseRadius);
                if (focusAnim == null)
                {
                    focusAnim = new Animation(165);
                }
                else
                {
                    focusAnim.Stop();
                    focusAnim.Clear();
                }
                focusAnim.AnimateTo(this, "Scale", focused ? new Vector3(1.06f, 1.06f, 1f) : Vector3.One, ExpressiveSpring);
                focusAnim.Play();
            }

            protected override void Dispose(DisposeTypes type)
            {
                if (focusAnim != null)
                {
                    focusAnim.Stop();
                    focusAnim.Dispose();
                    focusAnim = null;
                }
                base.Dispose(type);
            }
        }

        // Greedy word wrap to lines of at most `max` characters (subtitles: the label sizes to its text).
        public static int CharsPerLine(int width, float pixelSize) => Math.Max(10, (int)(width / (pixelSize * 0.55f)));

        public static float EstimateTextWidth(string text, float pixelSize) => (text?.Length ?? 0) * pixelSize * 0.55f;

        public static List<string> WrapLines(string text, int max)
        {
            var lines = new List<string>();
            if (string.IsNullOrEmpty(text))
            {
                lines.Add("");
                return lines;
            }
            max = Math.Max(1, max);
            foreach (string paragraph in text.Replace("\r", "").Split('\n'))
            {
                var line = new System.Text.StringBuilder();
                foreach (string raw in paragraph.Split(' '))
                {
                    string word = raw;
                    while (word.Length > max)
                    {
                        if (line.Length > 0)
                        {
                            lines.Add(line.ToString());
                            line.Clear();
                        }
                        lines.Add(word.Substring(0, max));
                        word = word.Substring(max);
                    }
                    if (word.Length == 0)
                    {
                        continue;
                    }
                    if (line.Length > 0 && line.Length + 1 + word.Length > max)
                    {
                        lines.Add(line.ToString());
                        line.Clear();
                    }
                    if (line.Length > 0)
                    {
                        line.Append(' ');
                    }
                    line.Append(word);
                }
                lines.Add(line.ToString());
            }
            while (lines.Count > 1 && lines[lines.Count - 1].Length == 0)
            {
                lines.RemoveAt(lines.Count - 1);
            }
            return lines;
        }

        // Manual word-wrapping for NUI labels whose height is sized from the line count up front.
        public static string Wrap(string text, int max) => string.Join("\n", WrapLines(text, max));

        private static int qrSerial;

        // QR code on a white `host` of size x size (which gives the quiet zone and the rounded corners);
        // replaces the previous code. Hides the host when there is nothing to draw. One bitmap rather than a
        // view per run of dark modules: a bug report URL makes ~3000 runs, seconds of UI thread on the TV.
        public static void DrawQr(View host, int size, System.Collections.Generic.List<string> rows)
        {
            foreach (View child in new System.Collections.Generic.List<View>(host.Children))
            {
                host.Remove(child);
                child.Dispose();
            }
            if (rows.Count == 0)
            {
                host.Hide();
                return;
            }
            int quiet = 3;
            int module = size / (rows.Count + 2 * quiet);
            int side = module * rows.Count;
            var image = new ImageView { ResourceUrl = WriteQrBitmap(rows, module), Size = new Size(side, side) };
            image.Position = new Position((size - side) / 2, (size - side) / 2);
            host.Add(image);
            host.Show();
        }

        public static void ClearQrCache()
        {
            try
            {
                string dir = Tizen.Applications.Application.Current.DirectoryInfo.Cache;
                if (string.IsNullOrEmpty(dir) || !System.IO.Directory.Exists(dir)) return;
                foreach (string old in System.IO.Directory.GetFiles(dir, "qr-*.bmp"))
                {
                    try { System.IO.File.Delete(old); } catch { }
                }
            }
            catch { }
        }

        // 24-bit BMP, `module` pixels per module (no scaling, so no blur), in the app's cache folder. A new
        // name each time: NUI caches images by URL.
        private static string WriteQrBitmap(System.Collections.Generic.List<string> rows, int module)
        {
            ClearQrCache();
            string dir = Tizen.Applications.Application.Current.DirectoryInfo.Cache;
            int side = module * rows.Count;
            int stride = (side * 3 + 3) & ~3;
            var bmp = new byte[54 + stride * side];
            void Put(int at, int value)
            {
                System.BitConverter.GetBytes(value).CopyTo(bmp, at);
            }
            bmp[0] = (byte)'B';
            bmp[1] = (byte)'M';
            Put(2, bmp.Length);
            Put(10, 54);
            Put(14, 40);
            Put(18, side);
            Put(22, side);   // positive: rows bottom-up
            bmp[26] = 1;
            bmp[28] = 24;
            Put(34, stride * side);
            for (int py = 0; py < side; py++)
            {
                string row = rows[(side - 1 - py) / module];
                int line = 54 + py * stride;
                for (int px = 0; px < side; px++)
                {
                    byte v = row[px / module] == '1' ? (byte)0 : (byte)255;
                    bmp[line + px * 3] = v;
                    bmp[line + px * 3 + 1] = v;
                    bmp[line + px * 3 + 2] = v;
                }
            }
            string path = System.IO.Path.Combine(dir, "qr-" + ++qrSerial + ".bmp");
            System.IO.File.WriteAllBytes(path, bmp);
            return path;
        }

        // Smoothly moves a view; reuses the previous Animation handle to avoid native alloc/dispose churn during key repeat.
        public static Animation Slide(View view, float x, float y, Animation previous, int ms = 200)
        {
            Animation anim;
            if (previous != null)
            {
                previous.Stop();
                previous.Clear();
                previous.Duration = ms;
                anim = previous;
            }
            else
            {
                anim = new Animation(ms);
            }
            anim.AnimateTo(view, "PositionX", x, EaseOut);
            anim.AnimateTo(view, "PositionY", y, EaseOut);
            anim.Play();
            return anim;
        }

        // GPU-composited opacity fade-in (zero CPU work per frame).
        public static Animation FadeIn(View view, Animation previous, int ms = 150, float fromOpacity = 0f)
        {
            Animation anim;
            if (previous != null)
            {
                previous.Stop();
                previous.Clear();
                previous.Duration = ms;
                anim = previous;
            }
            else
            {
                anim = new Animation(ms);
            }
            view.Opacity = fromOpacity;
            view.Show();
            anim.AnimateTo(view, "Opacity", 1f, EaseOut);
            anim.Play();
            return anim;
        }

        // GPU-composited slide + fade entrance for drawers and pop-up panels.
        public static Animation SlideFadeIn(View view, float targetX, float targetY, float offsetX, float offsetY, Animation previous, int ms = 180)
        {
            Animation anim;
            if (previous != null)
            {
                previous.Stop();
                previous.Clear();
                previous.Duration = ms;
                anim = previous;
            }
            else
            {
                anim = new Animation(ms);
            }
            view.Position = new Position(targetX + offsetX, targetY + offsetY);
            view.Opacity = 0f;
            view.Show();
            if (offsetX != 0f) anim.AnimateTo(view, "PositionX", targetX, EaseOut);
            if (offsetY != 0f) anim.AnimateTo(view, "PositionY", targetY, EaseOut);
            anim.AnimateTo(view, "Opacity", 1f, EaseOut);
            anim.Play();
            return anim;
        }

        // Single-axis GPU glide for shared focus pills, tooltips, and switch knobs.
        public static Animation SlideY(View view, float y, Animation previous, int ms = 170, AlphaFunction curve = null)
        {
            Animation anim;
            if (previous != null)
            {
                previous.Stop();
                previous.Clear();
                previous.Duration = ms;
                anim = previous;
            }
            else
            {
                anim = new Animation(ms);
            }
            anim.AnimateTo(view, "PositionY", y, curve ?? ExpressiveSpring);
            anim.Play();
            return anim;
        }

        public static Animation SlideX(View view, float x, Animation previous, int ms = 160, AlphaFunction curve = null)
        {
            Animation anim;
            if (previous != null)
            {
                previous.Stop();
                previous.Clear();
                previous.Duration = ms;
                anim = previous;
            }
            else
            {
                anim = new Animation(ms);
            }
            anim.AnimateTo(view, "PositionX", x, curve ?? ExpressiveSpring);
            anim.Play();
            return anim;
        }

        // Tight reverse slide + fade exit for drawers and pop-up panels.
        public static Animation SlideFadeOut(View view, float offsetX, float offsetY, Animation previous, int ms = 135, Action onFinished = null)
        {
            if (previous != null)
            {
                previous.Stop();
                previous.Dispose();
            }
            var anim = new Animation(ms);
            if (offsetX != 0f) anim.AnimateTo(view, "PositionX", view.PositionX + offsetX, EaseOut);
            if (offsetY != 0f) anim.AnimateTo(view, "PositionY", view.PositionY + offsetY, EaseOut);
            anim.AnimateTo(view, "Opacity", 0f, EaseOut);
            anim.Finished += (s, e) =>
            {
                if (onFinished != null)
                {
                    onFinished();
                }
                else
                {
                    view.Hide();
                }
            };
            anim.Play();
            return anim;
        }
    }
}

using ForgeTube.Data;
using Tizen.NUI.BaseComponents;

namespace ForgeTube.Ui
{
    // A full-screen page managed by App's screen stack. Screens do their own focus handling:
    // the remote only sends arrows / Return / Back, so a simple index model beats NUI's FocusManager.
    public abstract class Screen
    {
        private sealed class ScreenRoot : View
        {
            public bool IsDisposed => Disposed;
        }

        private readonly ScreenRoot root = new ScreenRoot
        {
            WidthResizePolicy = Tizen.NUI.ResizePolicyType.FillToParent,
            HeightResizePolicy = Tizen.NUI.ResizePolicyType.FillToParent,
        };

        public View Root => root;
        protected bool IsDisposed => root.IsDisposed;

        protected App App { get; }
        protected YouTube.AsyncScope Scope { get; private set; } = new YouTube.AsyncScope();

        protected void ResetScope()
        {
            Scope?.Dispose();
            Scope = new YouTube.AsyncScope();
        }

        protected void CancelScope() => Scope?.Cancel();

        protected Screen(App app)
        {
            App = app;
        }

        public virtual void OnShow()
        {
        }

        public virtual void OnHide()
        {
        }

        // Called right before Root.Dispose() when a screen is permanently removed.
        public virtual void OnDestroy()
        {
            Scope?.Dispose();
        }

        public virtual void SetFocused(bool focused)
        {
        }

        // Called when the app goes to background (Home button, other app, another HDMI source): release scarce resources.
        public virtual void OnPause()
        {
        }

        // The app is back in the foreground and this screen is the one on display again.
        public virtual void OnResume()
        {
        }

        // Returns true when the key was consumed. Unconsumed Back pops the screen.
        public abstract bool OnKey(string key);

        // Optional key-release notification (used for instant long-press seek commit).
        public virtual void OnKeyUp(string key)
        {
        }
    }
}

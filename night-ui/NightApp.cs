using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Reflection;
using System.Text;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Controls.Primitives;
using System.Windows.Documents;
using System.Windows.Input;
using System.Windows.Markup;
using System.Windows.Media;
using System.Windows.Media.Imaging;
using System.Windows.Shapes;
using System.Windows.Shell;
using System.Windows.Threading;
using System.Xml;
using Path = System.Windows.Shapes.Path;

namespace Gt5Night
{
    // A-Spec Night Run — WPF prototype of the UI layer.
    // The design is the approved 1440 x 900 mockup; a Viewbox scales it to the window.
    // Play and Display are interactive.  Accent colours are the 12 GT Mode "My Home Theme Color"
    // swatches (sampled from the game screen) plus the fan theme's original A-Spec Red.
    class NightTheme
    {
        public string Id, Name;
        public Color Top, Mid, Deep;
        public NightTheme(string id, string name, int r, int g, int b, int r2, int g2, int b2, int r3, int g3, int b3)
        {
            Id = id; Name = name;
            Top = Color.FromRgb((byte)r, (byte)g, (byte)b);
            Mid = Color.FromRgb((byte)r2, (byte)g2, (byte)b2);
            Deep = Color.FromRgb((byte)r3, (byte)g3, (byte)b3);
        }
    }

    class NightOption
    {
        public string Label, Value;
        public NightOption(string label, string value) { Label = label; Value = value; }
    }

    // Adapter to the settings code that already ships inside GT5Launcher.exe.  Reflection lets the
    // WPF prototype reuse its battle-tested settings.bat reader/writer (including hand edits and
    // the fields it keeps in sync) while the UI migration is in progress.  The WinForms launcher
    // stays the fallback when that executable is absent.
    class NightSettings
    {
        readonly object inner;
        readonly MethodInfo get, set, save;
        readonly string path;
        public readonly bool Available;
        public string Error = "";
        public NightSettings(string root)
        {
            path = System.IO.Path.Combine(root, "GT5", "settings.bat");
            try
            {
                string exe = System.IO.Path.Combine(root, "GT5Launcher.exe");
                if (!File.Exists(exe)) { Error = "GT5Launcher.exe is not built"; return; }
                // Load the bytes: like this file, installs that came from the web carry Mark of
                // the Web, and LoadFrom would be blocked by CAS with "Operation is not supported".
                var asm = Assembly.Load(File.ReadAllBytes(exe));
                var t = asm.GetType("Gt5Launcher.Settings", false);
                if (t == null) { Error = "Settings type not found"; return; }
                var ci = t.GetConstructor(BindingFlags.Instance | BindingFlags.Public | BindingFlags.NonPublic, null, new[] { typeof(string) }, null);
                if (ci == null) { Error = "Settings constructor not found"; return; }
                inner = ci.Invoke(new object[] { path });
                get = t.GetMethod("Get", new[] { typeof(string) });
                set = t.GetMethod("Set", new[] { typeof(string), typeof(string) });
                save = t.GetMethod("Save", Type.EmptyTypes);
                Available = get != null && set != null && save != null;
                if (!Available) Error = "Settings methods not found";
            }
            catch (Exception ex) { Error = ex.GetType().Name + ": " + ex.Message; }
        }
        public string Get(string key)
        {
            if (!Available) return "";
            try { return (string)get.Invoke(inner, new object[] { key }) ?? ""; } catch { return ""; }
        }
        public bool Put(string key, string value)
        {
            if (!Available) return false;
            try { set.Invoke(inner, new object[] { key, value ?? "" }); save.Invoke(inner, null); return true; }
            catch (Exception ex) { Error = ex.GetType().Name + ": " + ex.Message; return false; }
        }
    }

    class NightNav
    {
        public Grid Root;
        public Path Slab;
        public TextBlock Num, Label;
        public string Key;
    }

    class NightField
    {
        public string Label;
        public string[] Options;
        public string TagWhenFirst;
        public string[] Tags;
        public Border Box;
        public Border PopupPanel;
        public Border[] OptionRows;
        public Popup DropDown;
        public TextBlock Value, Tag;
        public Path Arrow;
        public bool Blue;
        public bool Muted;
        public bool Add;
        public int Index;
        public string BaseName;
        public string Key;
        public string[] Values;
        public int DefaultIndex;
    }

    class NightApp : Application
    {
        [STAThread]
        public static void Main(string[] args)
        {
            try
            {
                var app = new NightApp();
                app.ShutdownMode = ShutdownMode.OnExplicitShutdown;
                var controller = new NightController(args);
                if (args.Length >= 2 && args[0] == "--render")
                {
                    string output = args[1];
                    string page = args.Length > 2 ? args[2] : "play";
                    string accent = args.Length > 3 ? args[3] : null;
                    var win = controller.Window;
                    win.WindowStartupLocation = WindowStartupLocation.Manual;
                    win.Left = -5000; win.Top = -5000;
                    win.ShowInTaskbar = false; win.ShowActivated = false;
                    win.Show();
                    app.Dispatcher.Invoke(DispatcherPriority.ApplicationIdle, new Action(delegate { }));
                    controller.ShowPage(page);
                    if (!string.IsNullOrEmpty(accent)) controller.PreviewAccent(accent);
                    if (args.Length > 4 && args[4] == "dropdown") controller.OpenDropdownForRender(3);
                    else if (args.Length > 5 && args[4].StartsWith("select="))
                        controller.SelectFieldForRender(int.Parse(args[4].Substring(7)), int.Parse(args[5]));
                    win.UpdateLayout();
                    app.Dispatcher.Invoke(DispatcherPriority.ApplicationIdle, new Action(delegate { }));
                    controller.RenderPng(output);
                    win.Close();
                    app.Shutdown();
                    return;
                }
                app.ShutdownMode = ShutdownMode.OnMainWindowClose;
                app.Run(controller.Window);
            }
            catch (Exception ex)
            {
                try { File.WriteAllText(System.IO.Path.Combine(AppDomain.CurrentDomain.BaseDirectory, "night-ui-error.txt"), ex.ToString()); } catch { }
                MessageBox.Show(ex.Message + "\n\n" + ex.GetType().Name, "GT5 Night — WPF prototype");
            }
        }
    }

    class NightController
    {
        public Window Window;
        public Grid Design;
        readonly string root;
        readonly NightSettings settings;
        readonly Viewbox fit;
        readonly Grid playPage, displayPage, specsGrid;
        readonly Canvas displayGroups;
        readonly StackPanel accentPalette, navPanel;
        readonly TextBlock sheetValue, footerStatus, sysPillText;
        readonly Border searchBox, resetButton, playButton;
        readonly Border sysPill;
        readonly Border minBtn, maxBtn, closeBtn;
        readonly Grid topBar;
        readonly Path slashOne, slashTwo, trackGlow, trackMid, trackThin, trackDash, bigFive;
        readonly Canvas trackLayer;
        readonly Viewbox bigFiveBox;
        readonly Rectangle grainLayer;
        readonly Image brandLogo;
        readonly StackPanel brandMonogram, brandCopy;
        readonly TextBlock brandSub;
        readonly List<NightNav> navs = new List<NightNav>();
        readonly List<NightField> fields = new List<NightField>();
        readonly TextBlock[] specValueBlocks = new TextBlock[6];
        readonly List<Border> swatches = new List<Border>();
        readonly NightTheme[] themes = new[]
        {
            new NightTheme("red", "A-Spec Red (original)", 237,63,55, 206,50,45, 166,31,29),
            new NightTheme("myhome-darkblue", "My Home 01 - Deep Navy", 29,53,77, 0,24,49, 0,15,30),
            new NightTheme("myhome-wine", "My Home 02 - Wine", 90,40,55, 63,11,26, 38,7,16),
            new NightTheme("myhome-forest", "My Home 03 - Forest", 29,77,61, 0,49,33, 0,30,20),
            new NightTheme("myhome-violet", "My Home 04 - Violet", 75,66,118, 47,38,91, 29,23,55),
            new NightTheme("myhome-crimson", "My Home 05 - Crimson", 149,49,68, 122,21,40, 74,13,24),
            new NightTheme("myhome-jade", "My Home 06 - Jade", 48,134,111, 19,107,83, 12,65,51),
            new NightTheme("myhome-ocean", "My Home 07 - Ocean", 49,102,144, 21,74,118, 13,45,71),
            new NightTheme("myhome-mulberry", "My Home 08 - Mulberry", 134,48,110, 107,19,82, 65,12,50),
            new NightTheme("myhome-copper", "My Home 09 - Copper", 134,73,48, 107,45,19, 65,27,12),
            new NightTheme("myhome-graphite", "My Home 10 - Graphite", 56,56,56, 28,28,28, 17,17,17),
            new NightTheme("myhome-steel", "My Home 11 - Steel", 83,83,83, 55,55,55, 33,33,33),
            new NightTheme("myhome-silver", "My Home 12 - Silver", 189,189,189, 164,164,164, 99,99,99)
        };
        string accentId = "red";
        string currentPage = "play";
        Popup dropdownPopup;
        NightField dropdownField;
        FontFamily heroFont = new FontFamily("Arial Black");
        FontFamily displayFont = new FontFamily("Bahnschrift");
        FontFamily monoFont = new FontFamily("Consolas");
        FontFamily bodyFont = new FontFamily("Segoe UI");

        public NightController(string[] args)
        {
            root = AppDomain.CurrentDomain.BaseDirectory;
            settings = new NightSettings(root);
            Window = LoadXamlWindow();
            Design = (Grid)Window.FindName("Design");
            fit = (Viewbox)Window.FindName("Fit");
            playPage = (Grid)Window.FindName("PlayPage");
            displayPage = (Grid)Window.FindName("DisplayPage");
            specsGrid = (Grid)Window.FindName("SpecsGrid");
            displayGroups = (Canvas)Window.FindName("DisplayGroups");
            accentPalette = (StackPanel)Window.FindName("AccentPalette");
            navPanel = (StackPanel)Window.FindName("NavPanel");
            sheetValue = (TextBlock)Window.FindName("SheetValue");
            footerStatus = (TextBlock)Window.FindName("FooterStatus");
            sysPillText = (TextBlock)Window.FindName("SysPillText");
            sysPill = (Border)Window.FindName("SysPill");
            searchBox = (Border)Window.FindName("SearchBox");
            resetButton = (Border)Window.FindName("ResetButton");
            playButton = (Border)Window.FindName("PlayButton");
            minBtn = (Border)Window.FindName("MinBtn");
            maxBtn = (Border)Window.FindName("MaxBtn");
            closeBtn = (Border)Window.FindName("CloseBtn");
            topBar = (Grid)Window.FindName("TopBar");
            slashOne = (Path)Window.FindName("SlashOne");
            slashTwo = (Path)Window.FindName("SlashTwo");
            trackGlow = (Path)Window.FindName("TrackGlow");
            trackMid = (Path)Window.FindName("TrackMid");
            trackThin = (Path)Window.FindName("TrackThin");
            trackDash = (Path)Window.FindName("TrackDash");
            trackLayer = (Canvas)Window.FindName("TrackLayer");
            bigFive = (Path)Window.FindName("BigFive");
            bigFiveBox = (Viewbox)Window.FindName("BigFiveBox");
            grainLayer = (Rectangle)Window.FindName("GrainLayer");
            brandLogo = (Image)Window.FindName("BrandLogo");
            brandMonogram = (StackPanel)Window.FindName("BrandMonogram");
            brandCopy = (StackPanel)Window.FindName("BrandCopy");
            brandSub = (TextBlock)Window.FindName("BrandSub");

            // Chromeless window: six pixels of invisible drag-resize frame, custom buttons in the top bar.
            WindowChrome.SetWindowChrome(Window, new WindowChrome
            {
                CaptionHeight = 0, ResizeBorderThickness = new Thickness(6),
                GlassFrameThickness = new Thickness(0), CornerRadius = new CornerRadius(0),
                UseAeroCaptionButtons = false
            });
            Window.Background = new SolidColorBrush(Color.FromRgb(8, 8, 10));
            Window.StateChanged += delegate { UpdateMaxGlyph(); };
            topBar.MouseLeftButtonDown += TopBarMouseDown;
            minBtn.MouseLeftButtonDown += delegate(object s, MouseButtonEventArgs e) { e.Handled = true; Window.WindowState = WindowState.Minimized; };
            maxBtn.MouseLeftButtonDown += delegate(object s, MouseButtonEventArgs e) { e.Handled = true; ToggleMaximize(); };
            closeBtn.MouseLeftButtonDown += delegate(object s, MouseButtonEventArgs e) { e.Handled = true; Window.Close(); };
            searchBox.MouseLeftButtonDown += delegate(object s, MouseButtonEventArgs e) { e.Handled = true; footerStatus.Text = "SEARCH  //  next WPF migration stage"; };
            resetButton.MouseLeftButtonDown += delegate(object s, MouseButtonEventArgs e) { e.Handled = true; ResetPage(); };
            playButton.MouseLeftButtonDown += delegate(object s, MouseButtonEventArgs e) { e.Handled = true; TryPlay(); };
            Window.KeyDown += delegate(object s, KeyEventArgs e)
            {
                if (e.Key == Key.F && Keyboard.Modifiers == ModifierKeys.Control) { searchBox.RaiseEvent(new MouseButtonEventArgs(Mouse.PrimaryDevice, 0, MouseButton.Left) { RoutedEvent = UIElement.MouseLeftButtonDownEvent }); e.Handled = true; }
            if (e.Key == Key.Escape) Window.Close();
            };

            LoadFonts();
            ApplyStaticTracking(Design);
            LoadBrandLogo();
            LoadTrack();
            LoadGrain();
            BuildAccentPalette();
            BuildNavigation();
            BuildSpecs();
            BuildDisplay();
            WireDynamicBrushes();
            string saved = ReadAccent();
            ApplyAccent(saved, false);
            ShowPage("play");
            if (settings != null && !settings.Available)
            {
                try { File.WriteAllText(System.IO.Path.Combine(root, "night-ui-settings-error.txt"), settings.Error); } catch { }
                footerStatus.Text = "Settings adapter unavailable  //  " + settings.Error;
            }
        }

        Window LoadXamlWindow()
        {
            var asm = Assembly.GetExecutingAssembly();
            using (var stream = asm.GetManifestResourceStream("GT5Night.NightUi.xaml"))
            {
                if (stream == null) throw new Exception("NightUi.xaml is missing from the executable resources.");
                using (var xml = XmlReader.Create(stream))
                {
                    var win = (Window)XamlReader.Load(xml);
                    return win;
                }
            }
        }

        void WireDynamicBrushes()
        {
            sysPillText.SetResourceReference(TextBlock.ForegroundProperty, "InkOnAccentBrush");
            slashOne.SetResourceReference(Shape.FillProperty, "SlashOneBrush");
            slashTwo.SetResourceReference(Shape.FillProperty, "SlashTwoBrush");
        }

        string ResourceText(string name)
        {
            using (var s = Assembly.GetExecutingAssembly().GetManifestResourceStream("GT5Night." + name))
            using (var r = new StreamReader(s, Encoding.UTF8))
                return r.ReadToEnd().Trim();
        }

        void LoadTrack()
        {
            Geometry track = Geometry.Parse(ResourceText("track-geometry.txt"));
            trackGlow.Data = track; trackMid.Data = track; trackThin.Data = track; trackDash.Data = track;

            // The fan-made "5" behind the page is an outline, not a filled watermark: build its
            // geometry from the same Russo One face as the mockup's -webkit-text-stroke.
            var face = new Typeface(heroFont, FontStyles.Normal, FontWeights.Normal, FontStretches.Normal);
            var five = new FormattedText("5", CultureInfo.InvariantCulture, FlowDirection.LeftToRight, face, 660, Brushes.White);
            bigFive.Data = five.BuildGeometry(new Point(0, 0));

            // The SVG's checkered start/finish strip at (90,330), rotated 75 degrees.
            var checker = new Canvas { Width = 20, Height = 34 };
            for (int i = 0; i < 8; i++)
            {
                var stripe = new Rectangle { Width = 2.4, Height = 34, Fill = SC(i % 2 == 0 ? Color.FromArgb(217, 233, 74, 64) : Color.FromArgb(217, 232, 238, 243)) };
                Canvas.SetLeft(stripe, -2 + i * 2.4); Canvas.SetTop(stripe, -17);
                checker.Children.Add(stripe);
            }
            var checkerTransform = new TransformGroup();
            checkerTransform.Children.Add(new RotateTransform(75));
            checkerTransform.Children.Add(new TranslateTransform(90, 330));
            checker.RenderTransform = checkerTransform;
            trackLayer.Children.Add(checker);

            // Sector markers from the same SVG: dark discs with a small mono numeral.
            int[,] marks = { { 330, 80, 3 }, { 560, 260, 5 }, { 520, 480, 7 }, { 880, 500, 9 }, { 930, 230, 11 }, { 1180, 180, 13 }, { 1130, 510, 15 }, { 650, 640, 17 } };
            for (int i = 0; i < marks.GetLength(0); i++)
            {
                int cx = marks[i, 0], cy = marks[i, 1];
                var disc = new Ellipse { Width = 26, Height = 26, Fill = SC(Color.FromArgb(204, 14, 17, 21)), Stroke = SC(Color.FromArgb(115, 220, 230, 238)), StrokeThickness = 1 };
                Canvas.SetLeft(disc, cx - 13); Canvas.SetTop(disc, cy - 13);
                trackLayer.Children.Add(disc);
                var number = new TextBlock { Text = marks[i, 2].ToString("00"), FontFamily = monoFont, FontSize = 11, Foreground = SC(Color.FromArgb(204, 220, 230, 238)), Width = 26, TextAlignment = TextAlignment.Center };
                Canvas.SetLeft(number, cx - 13); Canvas.SetTop(number, cy - 8);
                trackLayer.Children.Add(number);
            }
        }

        void LoadGrain()
        {
            try
            {
                string grain = System.IO.Path.Combine(root, "night-ui", "grain.png");
                if (!File.Exists(grain)) return;
                var b = new BitmapImage();
                b.BeginInit(); b.CacheOption = BitmapCacheOption.OnLoad; b.UriSource = new Uri(grain); b.EndInit(); b.Freeze();
                grainLayer.Fill = new ImageBrush(b) { TileMode = TileMode.Tile, Stretch = Stretch.Fill, Viewport = new Rect(0, 0, 256, 256), ViewportUnits = BrushMappingMode.Absolute };
            }
            catch { }
        }

        // The upstream launcher's logo is the game's own disc icon: GT5\vfs\PS3_GAME\ICON0.PNG.
        // Use it when the game/installed build is present; otherwise keep the original painted GT5
        // monogram used by the mockup so a source checkout still looks complete.
        void LoadBrandLogo()
        {
            try
            {
                string icon = System.IO.Path.Combine(root, "GT5", "vfs", "PS3_GAME", "ICON0.PNG");
                if (!File.Exists(icon)) return;
                var bi = new BitmapImage();
                bi.BeginInit();
                bi.CacheOption = BitmapCacheOption.OnLoad;
                bi.UriSource = new Uri(icon);
                bi.EndInit();
                bi.Freeze();
                Window.Icon = bi;
                // Crop the transparent padding so the metallic GT emblem sits comfortably in the
                // 82 px header next to the two-line brand label.
                var bgra = new FormatConvertedBitmap(bi, PixelFormats.Bgra32, null, 0);
                int w = bgra.PixelWidth, h = bgra.PixelHeight, stride = w * 4;
                var pixels = new byte[stride * h];
                bgra.CopyPixels(pixels, stride, 0);
                int minX = w, minY = h, maxX = -1, maxY = -1;
                for (int y = 0; y < h; y++)
                    for (int x = 0; x < w; x++)
                        if (pixels[y * stride + x * 4 + 3] > 16)
                        {
                            if (x < minX) minX = x; if (x > maxX) maxX = x;
                            if (y < minY) minY = y; if (y > maxY) maxY = y;
                        }
                BitmapSource shown = bgra;
                if (maxX >= minX && maxY >= minY)
                    shown = new CroppedBitmap(bgra, new Int32Rect(minX, minY, maxX - minX + 1, maxY - minY + 1));
                brandLogo.Source = shown;
                brandLogo.Visibility = Visibility.Visible;
                brandMonogram.Visibility = Visibility.Collapsed;
                brandCopy.Margin = new Thickness(12, 0, 0, 0);
                brandSub.FontSize = 6.2;
            }
            catch { }
        }

        // Loads the optional SIL OFL fonts copied from the HTML mockup.  If a file is missing the
        // installed fallback family is kept, so a checkout without the font files still runs.
        FontFamily TryFont(string dir, string file, string family, string fallback)
        {
            try
            {
                string path = System.IO.Path.Combine(dir, file);
                if (!File.Exists(path)) return new FontFamily(fallback);
                var uri = new Uri(dir.TrimEnd('\\') + "\\");
                var ff = new FontFamily(uri, "./#" + family);
                var faces = ff.GetTypefaces();
                if (faces == null || faces.Count == 0) return new FontFamily(fallback);
                return ff;
            }
            catch { return new FontFamily(fallback); }
        }

        void LoadFonts()
        {
            string dir = System.IO.Path.Combine(root, "night-ui", "fonts");
            if (Directory.Exists(dir))
            {
                heroFont = TryFont(dir, "RussoOne-Regular.ttf", "Russo One", "Arial Black");
                displayFont = TryFont(dir, "RussoOne-Regular.ttf", "Russo One", "Bahnschrift");
                FontFamily exo = TryFont(dir, "Exo2-Variable.ttf", "Exo 2", "Segoe UI");
                if (exo.Source != "Segoe UI") bodyFont = exo;
                monoFont = TryFont(dir, "IBMPlexMono-Regular.ttf", "IBM Plex Mono", "Consolas");
            }
            Window.FontFamily = bodyFont;
            Window.Resources["HeroFont"] = heroFont;
            Window.Resources["DisplayFont"] = displayFont;
            Window.Resources["MonoFont"] = monoFont;
        }

        // WPF TextBlock has no letter-spacing. The mockup's tracking is an important part of its
        // motorsport voice, so tracked labels get U+200A hair spaces between glyphs, scaled from
        // the CSS px value. Body paragraphs and changing values are never touched.
        static void Track(TextBlock tb, double cssPx)
        {
            if (tb == null || string.IsNullOrEmpty(tb.Text) || tb.Text.IndexOf('\u200A') >= 0) return;
            // Measured on this machine: one U+200A advance is about 0.133 em in the bundled
            // faces. Round to the nearest number of hair spaces; skip sub-half-space tracking.
            int count = (int)Math.Round(cssPx / (tb.FontSize * 0.133));
            if (count <= 0) return;
            string gap = new string('\u200A', count);
            var sb = new StringBuilder();
            for (int i = 0; i < tb.Text.Length; i++)
            {
                sb.Append(tb.Text[i]);
                if (i < tb.Text.Length - 1) sb.Append(gap);
            }
            tb.Text = sb.ToString();
        }

        void ApplyStaticTracking(DependencyObject parent)
        {
            foreach (object child in LogicalTreeHelper.GetChildren(parent))
            {
                var tb = child as TextBlock;
                if (tb != null)
                {
                    string t = tb.Text ?? ""; double tr = 0;
                    if (Math.Abs(tb.FontSize - 9.5) < 0.2 && (t == "01" || t == "02" || t == "GRAN TURISMO 5" || t == "SYSTEM" || t.StartsWith("  / "))) tr = 1.85;
                    else if (Math.Abs(tb.FontSize - 8.2) < 0.2 && t == "GT5–RC / MOTORSPORT DIVISION") tr = 1.75;
                    else if (Math.Abs(tb.FontSize - 21) < 0.2 && t.StartsWith("A LEGEND")) tr = 2.0;
                    else if (Math.Abs(tb.FontSize - 12) < 0.2 && t == "CURRENT SETUP") tr = 0.55;
                    else if (Math.Abs(tb.FontSize - 8) < 0.2 && t.StartsWith("6 PARAMETERS")) tr = 1.45;
                    else if (Math.Abs(tb.FontSize - 8.2) < 0.2 && t == "SEARCH SETTINGS") tr = 1.25;
                    else if (Math.Abs(tb.FontSize - 7.5) < 0.2 && t == "CTRL F") tr = 0.6;
                    else if (Math.Abs(tb.FontSize - 14) < 0.2 && t.StartsWith("FRAME RATE.")) tr = 1.05;
                    else if (Math.Abs(tb.FontSize - 8.3) < 0.2) tr = 1.45;
                    else if (Math.Abs(tb.FontSize - 11) < 0.2 && t == "RESET PAGE") tr = 0.35;
                    else if (Math.Abs(tb.FontSize - 22) < 0.2 && t == "PLAY") tr = 1.0;
                    if (tr > 0) Track(tb, tr);
                }
                var dep = child as DependencyObject;
                if (dep != null) ApplyStaticTracking(dep);
            }
        }

        // ---------------------------------------------------------------- accent colours
        static float Lum(Color c) { return (0.2126f * c.R + 0.7152f * c.G + 0.0722f * c.B) / 255f; }
        static Color Mix(Color a, Color b, float t)
        {
            return Color.FromRgb((byte)Math.Round(a.R + (b.R - a.R) * t), (byte)Math.Round(a.G + (b.G - a.G) * t), (byte)Math.Round(a.B + (b.B - a.B) * t));
        }
        static Color Alpha(Color c, double a) { return Color.FromArgb((byte)Math.Round(255 * a), c.R, c.G, c.B); }
        static LinearGradientBrush VG(params GradientStop[] stops)
        {
            var b = new LinearGradientBrush { StartPoint = new Point(0.5, 0), EndPoint = new Point(0.5, 1) };
            foreach (var s in stops) b.GradientStops.Add(s);
            b.Freeze(); return b;
        }
        static LinearGradientBrush HG(params GradientStop[] stops)
        {
            var b = new LinearGradientBrush { StartPoint = new Point(0, 0.5), EndPoint = new Point(1, 0.5) };
            foreach (var s in stops) b.GradientStops.Add(s);
            b.Freeze(); return b;
        }
        static GradientStop GS(Color c, double o) { return new GradientStop(c, o); }
        static SolidColorBrush SC(Color c) { var b = new SolidColorBrush(c); b.Freeze(); return b; }

        NightTheme Theme(string id)
        {
            foreach (var t in themes) if (string.Equals(t.Id, id, StringComparison.OrdinalIgnoreCase)) return t;
            return themes[0];
        }

        public void ApplyAccent(string id) { ApplyAccent(id, true); }
        public void PreviewAccent(string id) { ApplyAccent(id, false); }
        void ApplyAccent(string id, bool save)
        {
            var t = Theme(id);
            accentId = t.Id;
            bool red = t.Id == "red";
            Color a = t.Top, hot = red ? Color.FromRgb(255, 92, 80) : Mix(a, Colors.White, 0.34f), deep = t.Deep;
            bool light = Lum(a) > 0.58f;
            Color ink = light ? Color.FromRgb(18, 18, 22) : Colors.White;
            // The mockup's button / active-slab gradients end around #c22a28..#c92e2b, not at
            // the near-black deep swatch used by the giant 5 and the slash tail.
            Color bottom = light ? t.Mid : Mix(a, Colors.Black, 0.18f);
            Window.Resources["AccentBrush"] = SC(a);
            Window.Resources["AccentHotBrush"] = SC(hot);
            Window.Resources["AccentDeepBrush"] = SC(deep);
            Window.Resources["InkOnAccentBrush"] = SC(ink);
            if (red)
            {
                // Exact CSS stops for the approved red direction.
                Window.Resources["PlayGradBrush"] = VG(GS(Color.FromRgb(255, 99, 87), 0), GS(Color.FromRgb(236, 64, 56), 0.42), GS(Color.FromRgb(201, 46, 43), 1));
                Window.Resources["PillGradBrush"] = VG(GS(Color.FromRgb(255, 107, 94), 0), GS(Color.FromRgb(237, 63, 55), 0.38), GS(Color.FromRgb(190, 38, 35), 1));
                Window.Resources["NavGradBrush"] = HG(GS(Color.FromRgb(243, 85, 74), 0), GS(Color.FromRgb(227, 59, 52), 0.57), GS(Color.FromRgb(194, 42, 40), 1));
                Window.Resources["NumberBrush"] = VG(GS(Color.FromRgb(255, 149, 130), 0), GS(Color.FromRgb(255, 90, 78), 0.25), GS(Color.FromRgb(232, 58, 51), 0.51), GS(Color.FromRgb(179, 34, 32), 0.82), GS(Color.FromRgb(133, 23, 22), 1));
            }
            else
            {
                Window.Resources["PlayGradBrush"] = VG(GS(Mix(a, Colors.White, 0.22f), 0), GS(a, 0.42), GS(bottom, 1));
                Window.Resources["PillGradBrush"] = VG(GS(Mix(a, Colors.White, 0.30f), 0), GS(a, 0.38), GS(Mix(a, Colors.Black, 0.22f), 1));
                Window.Resources["NavGradBrush"] = HG(GS(Mix(a, Colors.White, 0.16f), 0), GS(a, 0.57), GS(bottom, 1));
                Window.Resources["NumberBrush"] = VG(GS(Mix(hot, Colors.White, 0.35f), 0), GS(hot, 0.25), GS(a, 0.51), GS(Mix(a, Colors.Black, 0.25f), 0.82), GS(deep, 1));
            }
            Window.Resources["AccentLineBrush"] = HG(GS(a, 0), GS(Alpha(a, 0.5f), 0.12), GS(Alpha(a, 0.08f), 0.42), GS(Alpha(a, 0), 1));
            Window.Resources["SpecLineBrush"] = HG(GS(a, 0), GS(Alpha(a, 0.18f), 0.45), GS(Alpha(a, 0), 1));
            Window.Resources["SpecLineSoftBrush"] = HG(GS(Alpha(a, 0.85f), 0), GS(Alpha(a, 0.14f), 0.45), GS(Alpha(a, 0), 1));
            if (red)
            {
                Window.Resources["SlashOneBrush"] = HG(GS(Color.FromArgb(0, 220, 51, 45), 0), GS(Color.FromArgb(77, 220, 51, 45), 0.19), GS(Color.FromArgb(235, 237, 61, 53), 0.55), GS(Color.FromRgb(213, 45, 42), 0.80), GS(Color.FromArgb(214, 164, 25, 25), 1));
                Window.Resources["SlashTwoBrush"] = HG(GS(Color.FromArgb(0, 241, 74, 64), 0), GS(Color.FromArgb(230, 241, 74, 64), 0.36), GS(Color.FromArgb(242, 255, 141, 124), 0.74), GS(Color.FromArgb(0, 241, 74, 64), 1));
            }
            else
            {
                Window.Resources["SlashOneBrush"] = HG(GS(Alpha(a, 0), 0), GS(Alpha(a, 0.30f), 0.19), GS(Alpha(a, 0.92f), 0.55), GS(Alpha(Mix(a, Colors.Black, 0.10f), 0.93f), 0.80), GS(Alpha(deep, 0.84f), 1));
                Window.Resources["SlashTwoBrush"] = HG(GS(Alpha(a, 0), 0), GS(Alpha(hot, 0.90f), 0.36), GS(Alpha(Mix(hot, Colors.White, 0.35f), 0.95f), 0.74), GS(Alpha(a, 0), 1));
            }
            if (playButton != null) playButton.Effect = new System.Windows.Media.Effects.DropShadowEffect { Color = a, BlurRadius = 17, ShadowDepth = 0, Opacity = 0.27 };
            if (sysPill != null) sysPill.Effect = new System.Windows.Media.Effects.DropShadowEffect { Color = a, BlurRadius = 12, ShadowDepth = 0, Opacity = 0.36 };
            for (int i = 0; i < swatches.Count; i++)
            {
                var sw = swatches[i];
                bool on = i < themes.Length && themes[i].Id == accentId;
                sw.BorderThickness = new Thickness(on ? 1.6 : 1);
                sw.BorderBrush = on ? Brushes.White : SC(Mix(themes[i].Top, Colors.White, 0.24f));
            }
            if (focused != null) ApplyFieldStyle(focused, true);
            if (save) SaveAccent(accentId);
        }

        string SettingsFile { get { return System.IO.Path.Combine(root, "GT5", "settings.bat"); } }
        string ReadAccent()
        {
            try
            {
                if (!File.Exists(SettingsFile)) return "red";
                foreach (var line in File.ReadAllLines(SettingsFile))
                    if (line.StartsWith("set \"GT5_LAUNCHER_ACCENT=", StringComparison.OrdinalIgnoreCase))
                        return line.Substring(25).TrimEnd('"');
            }
            catch { }
            return "red";
        }
        void SaveAccent(string id)
        {
            try
            {
                if (!File.Exists(SettingsFile)) return;
                string[] lines = File.ReadAllLines(SettingsFile);
                bool found = false;
                for (int i = 0; i < lines.Length; i++)
                    if (lines[i].StartsWith("set \"GT5_LAUNCHER_ACCENT=", StringComparison.OrdinalIgnoreCase))
                    { lines[i] = "set \"GT5_LAUNCHER_ACCENT=" + id + "\""; found = true; break; }
                if (!found) { var list = new List<string>(lines); list.Add("set \"GT5_LAUNCHER_ACCENT=" + id + "\""); lines = list.ToArray(); }
                File.WriteAllLines(SettingsFile, lines, new UTF8Encoding(false));
            }
            catch { }
        }

        void BuildAccentPalette()
        {
            foreach (var t in themes)
            {
                var sw = new Border
                {
                    Width = 14, Height = 14, Margin = new Thickness(0, 0, 4, 0), CornerRadius = new CornerRadius(2),
                    BorderThickness = new Thickness(1), Cursor = Cursors.Hand, Tag = t.Id, ToolTip = t.Name
                };
                var bg = VG(GS(t.Top, 0), GS(t.Mid, 0.55), GS(t.Deep, 1));
                sw.Background = bg;
                sw.BorderBrush = SC(Mix(t.Top, Colors.White, 0.24f));
                string id = t.Id;
                sw.MouseLeftButtonDown += delegate(object s, MouseButtonEventArgs e) { e.Handled = true; ApplyAccent(id, true); };
                accentPalette.Children.Add(sw);
                swatches.Add(sw);
            }
        }

        // ---------------------------------------------------------------- navigation
        void BuildNavigation()
        {
            AddRailHeading("RACE CONTROL", false);
            AddNav("01", "START", "play", true);
            AddNav("02", "DISPLAY", "display", true);
            AddNav("03", "DETAIL", null, false);
            AddNav("04", "CONTROLS", null, false);
            AddNav("05", "GAME", null, false);
            var div = new Border { Height = 1, Margin = new Thickness(21, 17, 21, 17) };
            div.SetResourceReference(Border.BackgroundProperty, "AccentBrush");
            div.Opacity = 0.45;
            navPanel.Children.Add(div);
            AddRailHeading("PIT LANE", true);
            AddNav("06", "MODS", null, false);
            AddNav("07", "LAN PLAY", null, false);
            AddNav("08", "UPDATES", null, false);
            AddNav("09", "HELP", null, false);
        }

        void AddRailHeading(string label, bool extraTop)
        {
            var sp = new StackPanel { Orientation = Orientation.Horizontal, Margin = new Thickness(21, extraTop ? 0 : 0, 0, 10) };
            var slash = new TextBlock { Text = "//", FontFamily = displayFont, FontWeight = FontWeights.Normal, FontSize = 10 };
            slash.SetResourceReference(TextBlock.ForegroundProperty, "AccentBrush");
            sp.Children.Add(slash);
            Track(slash, 1.2);
            var heading = new TextBlock { Text = " " + label, FontFamily = displayFont, FontWeight = FontWeights.Normal, FontSize = 10, Foreground = SC(Color.FromRgb(102, 104, 116)) };
            Track(heading, 1.2);
            sp.Children.Add(heading);
            navPanel.Children.Add(sp);
        }

        void AddNav(string number, string name, string key, bool enabled)
        {
            var item = new NightNav { Key = key };
            var g = new Grid { Height = 46, Background = Brushes.Transparent, Cursor = key != null ? Cursors.Hand : Cursors.Arrow };
            var slab = new Path { Data = Geometry.Parse("M0,0 H216 L230,23 L216,46 H0 Z"), Stretch = Stretch.Fill, Fill = Brushes.Transparent };
            g.Children.Add(slab);
            var sp = new StackPanel { Orientation = Orientation.Horizontal, VerticalAlignment = VerticalAlignment.Center, Margin = new Thickness(24, 0, 0, 0) };
            var num = new TextBlock { Text = number, Width = 37, FontFamily = monoFont, FontWeight = FontWeights.Medium, FontSize = 9, Foreground = SC(Color.FromRgb(104, 106, 117)), VerticalAlignment = VerticalAlignment.Center };
            var label = new TextBlock { Text = name, FontFamily = displayFont, FontWeight = FontWeights.Normal, FontSize = 17, Foreground = SC(Color.FromRgb(154, 155, 165)), VerticalAlignment = VerticalAlignment.Center, Margin = new Thickness(0, 2, 0, 0) };
            Track(num, 0.9); Track(label, 0.25);
            sp.Children.Add(num); sp.Children.Add(label);
            g.Children.Add(sp);
            item.Root = g; item.Slab = slab; item.Num = num; item.Label = label;
            string navKey = key; string navName = name;
            g.MouseEnter += delegate { if (currentPage != navKey) { slab.Fill = SC(Color.FromArgb(20, 255, 255, 255)); label.Foreground = SC(Color.FromRgb(228, 229, 235)); } };
            g.MouseLeave += delegate { if (currentPage != navKey) { slab.Fill = Brushes.Transparent; label.Foreground = SC(Color.FromRgb(154, 155, 165)); } };
            g.MouseLeftButtonDown += delegate(object s, MouseButtonEventArgs e)
            {
                e.Handled = true;
                if (navKey != null) ShowPage(navKey);
                else footerStatus.Text = navName + "  //  next WPF migration stage";
            };
            navPanel.Children.Add(g);
            navs.Add(item);
        }

        // ---------------------------------------------------------------- play sheet
        void BuildSpecs()
        {
            string[,] spec =
            {
                { "RENDERER", "DirectX", "12", "01" },
                { "RESOLUTION", "1080p", "", "02" },
                { "WINDOW", "Borderless full screen", "", "03" },
                { "FRAME RATE", "60", "fps", "04" },
                { "STEERING WHEEL", "Use one if connected", "", "05" },
                { "GAME LANGUAGE", "Same as Windows", "", "06" }
            };
            double[] widths = { 1.05, 0.77, 1.42, 0.86, 1.38, 1.20 };
            specsGrid.ColumnDefinitions.Clear();
            for (int c = 0; c < 6; c++) specsGrid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(widths[c], GridUnitType.Star) });
            for (int c = 0; c < 6; c++)
            {
                var cell = new Border { BorderThickness = new Thickness(0, 2, 0, 0) };
                cell.SetResourceReference(Border.BackgroundProperty, "SpecGrad");
                cell.SetResourceReference(Border.BorderBrushProperty, c < 2 ? "SpecLineBrush" : "SpecLineSoftBrush");
                if (c < 5) cell.Margin = new Thickness(0, 0, 1, 0);
                Grid.SetColumn(cell, c);
                var inner = new Grid { Margin = new Thickness(15, 12, 14, 13) };
                inner.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
                inner.RowDefinitions.Add(new RowDefinition { Height = new GridLength(1, GridUnitType.Star) });
                var k = new TextBlock { Text = spec[c, 0], FontFamily = monoFont, FontWeight = FontWeights.Medium, FontSize = 8, Foreground = SC(Color.FromRgb(146, 148, 160)) };
                Track(k, 1.5);
                inner.Children.Add(k);
                var val = new TextBlock { VerticalAlignment = VerticalAlignment.Bottom, TextTrimming = TextTrimming.CharacterEllipsis };
                specValueBlocks[c] = val;
                SetSpecRuns(val, spec[c, 1], spec[c, 2]);
                Grid.SetRow(val, 1); inner.Children.Add(val);
                var tick = new TextBlock { Text = spec[c, 3], FontFamily = monoFont, FontSize = 8, FontWeight = FontWeights.Normal, HorizontalAlignment = HorizontalAlignment.Right, VerticalAlignment = VerticalAlignment.Top, Opacity = 0.75 };
                tick.SetResourceReference(TextBlock.ForegroundProperty, "AccentHotBrush");
                inner.Children.Add(tick);
                cell.Child = inner;
                specsGrid.Children.Add(cell);
            }
        }

        void SetSpecRuns(TextBlock val, string main, string small)
        {
            val.Inlines.Clear();
            val.Inlines.Add(new Run(main) { FontSize = 15.2, FontWeight = FontWeights.SemiBold, Foreground = SC(Color.FromRgb(241, 242, 245)) });
            if (!string.IsNullOrEmpty(small)) val.Inlines.Add(new Run(" " + small) { FontSize = 10.5, FontWeight = FontWeights.Medium, Foreground = SC(Color.FromRgb(155, 157, 169)) });
        }

        // Keep the Play sheet honest: its Resolution, Window and Frame rate cards follow the
        // settings saved from Display.  Other cards keep the mockup's sample text until their
        // pages are migrated.
        void RefreshPlaySummary()
        {
            if (settings == null || !settings.Available || specValueBlocks[0] == null) return;
            string renderer = settings.Get("GT5_RENDERER") == "vulkan" ? "Vulkan" : "DirectX";
            SetSpecRuns(specValueBlocks[0], renderer, renderer == "DirectX" ? "12" : "");
            string res = NormalizeSettingValue("LD_RES_TARGET", settings.Get("LD_RES_TARGET"));
            string resText = res == "" ? "1080p" : res == "2160" ? "4K" : res == "2880" ? "5K" : res == "1440" ? "1440p" : res == "720" ? "720p" : res + "p";
            SetSpecRuns(specValueBlocks[1], resText, "");
            string win = settings.Get("GT5_LAUNCH_WINDOW").ToLowerInvariant();
            SetSpecRuns(specValueBlocks[2], win == "borderless" ? "Borderless full screen" : win == "max" ? "Maximized window" : "Window", "");
            SetSpecRuns(specValueBlocks[3], settings.Get("GT5_SPEED") == "30" ? "30" : "60", "fps");
        }

        // ---------------------------------------------------------------- display sheet
        void BuildDisplay()
        {
            // Four paired panel groups, laid out on the same 1210 x 734 stage as the mockup.
            BuildPanel(false, 44, 199, "FRAME & MOTION", "A1 / 3", new[]
            {
                new NightField { Label = "Frame rate", Key = "GT5_SPEED", Options = new[] { "60 fps", "30 fps" }, Values = new[] { "", "30" } },
                new NightField { Label = "Frame generation", Key = "LD_FRAMEGEN", Options = new[] { "Off", "On", "Only in replays" }, Values = new[] { "", "1", "replay" }, Muted = true },
                new NightField { Label = "Vertical sync", Key = "LD_PRESENT_SYNC", Options = new[] { "On", "Off" }, Values = new[] { "", "0" } }
            });
            BuildPanel(false, 614.5, 199, "RESOLUTION & WINDOW", "B1 / 3", new[]
            {
                new NightField { Label = "Resolution", Key = "LD_RES_TARGET", DefaultIndex = 5,
                    Options = new[] { "240p", "360p", "480p", "540p", "720p", "1080p", "1440p", "4K", "5K" },
                    Values = new[] { "240", "360", "480", "540", "720", "", "1440", "2160", "2880" } },
                new NightField { Label = "Window mode", Key = "GT5_LAUNCH_WINDOW", DefaultIndex = 2,
                    Options = new[] { "Window", "Maximized window", "Borderless full screen" }, Values = new[] { "windowed", "max", "borderless" } },
                new NightField { Label = "Screen shape", Key = "PS3_ASPECT",
                    Options = new[] { "Auto", "16:9", "21:9", "32:9" }, Values = new[] { "auto", "16:9", "21:9", "32:9" },
                    Tags = new[] { "YOUR MONITOR", "", "", "" } }
            });
            var aa = new List<NightOption>
            {
                new NightOption("Off", ""), new NightOption("SMAA", "smaa"),
                new NightOption("DLSS: Quality", "dlss_q"), new NightOption("DLSS: Balanced", "dlss_b"),
                new NightOption("DLSS: Performance", "dlss_p"), new NightOption("DLSS: Ultra Performance", "dlss_u"),
                new NightOption("DLAA", "dlaa"),
                new NightOption("FSR: Native AA", "fsr_aa"), new NightOption("FSR: Quality", "fsr_q"),
                new NightOption("FSR: Balanced", "fsr_b"), new NightOption("FSR: Performance", "fsr_p")
            };
            string[] aaLabels = new string[aa.Count], aaValues = new string[aa.Count];
            for (int ai = 0; ai < aa.Count; ai++) { aaLabels[ai] = aa[ai].Label; aaValues[ai] = aa[ai].Value; }
            BuildPanel(true, 44, 431, "ANTI-ALIASING & SHADERS", "A2 / 3", new[]
            {
                new NightField { Label = "Anti-aliasing", Key = "LD_AA", Options = aaLabels, Values = aaValues, Muted = true },
                new NightField { Label = "NVIDIA DLSS", Options = new[] { "NVIDIA upscaling module" }, Muted = true, Add = true },
                new NightField { Label = "Asynchronous shader loading", Key = "LD_SHADERS", Options = new[] { "On", "Off" }, Values = new[] { "", "wait" }, Blue = true }
            });
            BuildPanel(true, 614.5, 431, "LIGHT & SURFACE", "B2 / 3", new[]
            {
                new NightField { Label = "Shadows", Key = "LD_SHADOWS", Options = new[] { "High", "Standard", "Ultra" }, Values = new[] { "", "standard", "ultra" } },
                new NightField { Label = "Sun shadow reach", Key = "PS3_SHADOW_REACH", Options = new[] { "As in the game", "Sharper close up", "Longer", "Much longer" }, Values = new[] { "", "sharp", "long", "longer2" }, Muted = true },
                new NightField { Label = "Car reflections", Key = "LD_REFLECTIONS", Options = new[] { "As in the game", "2x sharper", "4x sharper" }, Values = new[] { "", "2", "4" }, Muted = true }
            });
            // the first field in the mockup is shown focused (Resolution)
            LoadFieldSettings();
            RefreshPlaySummary();
            if (fields.Count > 3) SetFocusStyle(fields[3], true);
        }

        string NormalizeSettingValue(string key, string value)
        {
            value = value ?? "";
            if (key == "LD_RES_TARGET" && value == "1080") return "";
            if (key == "LD_SHADERS" && value == "bg") return "";
            if (key == "LD_SHADERS" && value != "wait") return "";
            if (key == "LD_PRESENT_SYNC") return value == "0" ? "0" : "";
            if (key == "GT5_SPEED") return value == "30" ? "30" : "";
            if (key == "GT5_LAUNCH_WINDOW" && value == "") return "borderless";
            if (key == "PS3_ASPECT" && value == "") return "auto";
            if (key == "LD_AA") return value.ToLowerInvariant();
            if (key == "PS3_SHADOW_REACH" && value == "longer") return "longer2";
            return value;
        }

        void LoadFieldSettings()
        {
            if (settings == null || !settings.Available) return;
            foreach (var f in fields)
            {
                if (string.IsNullOrEmpty(f.Key) || f.Add || f.Values == null) continue;
                string actual = NormalizeSettingValue(f.Key, settings.Get(f.Key));
                int found = Array.IndexOf(f.Values, actual);
                if (found < 0) {
                    string low = actual.ToLowerInvariant();
                    for (int i = 0; i < f.Values.Length; i++) if (f.Values[i].ToLowerInvariant() == low) { found = i; break; }
                }
                if (found >= 0)
                {
                    f.Index = found;
                    f.Value.Text = f.Options[found];
                    if (f.Tags != null) { f.Tag.Text = f.Tags[found]; Track(f.Tag, 0.95); }
                }
            }
        }

        void BuildPanel(bool blue, double x, double y, string title, string code, NightField[] rows)
        {
            var panel = new Grid { Width = 551.5, Height = 210 };
            panel.Clip = Geometry.Parse("M0,0 L536.5,0 L551.5,15 L551.5,210 L0,210 Z");
            var back = new Border { BorderThickness = new Thickness(1), BorderBrush = SC(Color.FromRgb(58, 58, 66)) };
            back.SetResourceReference(Border.BackgroundProperty, "PanelGrad");
            panel.Children.Add(back);
            var topLine = new Rectangle { Height = 2, VerticalAlignment = VerticalAlignment.Top, IsHitTestVisible = false };
            topLine.SetResourceReference(Shape.FillProperty, blue ? "BlueLineBrush" : "AccentLineBrush");
            panel.Children.Add(topLine);
            // The thin diagonal highlight along the clipped top-right corner.
            panel.Children.Add(new Path { Data = Geometry.Parse("M536.5,0 L551.5,15"), Stroke = SC(Color.FromArgb(150, 85, 85, 93)), StrokeThickness = 1, IsHitTestVisible = false });
            var inner = new StackPanel { Margin = new Thickness(19, 16, 19, 19) };
            var head = new Grid();
            head.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
            head.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
            head.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
            var bar = new Border { Width = 3, Height = 16, VerticalAlignment = VerticalAlignment.Center };
            bar.SetResourceReference(Border.BackgroundProperty, blue ? "BlueBrush" : "AccentBrush");
            head.Children.Add(bar);
            var htitle = new TextBlock { Text = title, FontFamily = displayFont, FontWeight = FontWeights.Normal, FontSize = 14.5, Margin = new Thickness(9, 0, 0, 0), Foreground = SC(Color.FromRgb(241, 242, 245)), VerticalAlignment = VerticalAlignment.Center };
            Track(htitle, 0.55);
            Grid.SetColumn(htitle, 1); head.Children.Add(htitle);
            var hcode = new TextBlock { Text = code, FontFamily = monoFont, FontSize = 7.5, Foreground = SC(Color.FromRgb(125, 127, 140)), VerticalAlignment = VerticalAlignment.Center };
            Track(hcode, 1.2);
            Grid.SetColumn(hcode, 2); head.Children.Add(hcode);
            inner.Children.Add(head);
            for (int ri = 0; ri < rows.Length; ri++)
            {
                var rowGrid = BuildRow(rows[ri]);
                // CSS collapses the header's 10 px bottom margin with the first row's 7 px top
                // margin: 10 px before row 1, 7 px between the later rows.
                if (ri == 0) rowGrid.Margin = new Thickness(0, 10, 0, 0);
                inner.Children.Add(rowGrid);
            }
            panel.Children.Add(inner);
            Canvas.SetLeft(panel, x); Canvas.SetTop(panel, y);
            displayGroups.Children.Add(panel);
        }

        Grid BuildRow(NightField row)
        {
            var g = new Grid { Height = 45, Margin = new Thickness(0, 7, 0, 0) };
            g.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(230) });
            g.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
            var labelBox = new StackPanel { Orientation = Orientation.Horizontal, VerticalAlignment = VerticalAlignment.Center };
            labelBox.Children.Add(new TextBlock { Text = row.Label, FontSize = 14.2, FontWeight = FontWeights.Medium, Foreground = SC(Color.FromRgb(228, 230, 236)), VerticalAlignment = VerticalAlignment.Center });
            var info = new Border { Width = 12, Height = 12, CornerRadius = new CornerRadius(6), BorderBrush = SC(Color.FromRgb(118, 120, 135)), BorderThickness = new Thickness(1), Margin = new Thickness(6, 0, 0, 0), VerticalAlignment = VerticalAlignment.Center };
            info.ToolTip = row.Label + " — " + row.Options[0] + (row.Options.Length > 1 ? " / …" : "");
            info.Child = new TextBlock { Text = "i", FontFamily = monoFont, FontSize = 6.9, Foreground = SC(Color.FromRgb(183, 185, 197)), HorizontalAlignment = HorizontalAlignment.Center, VerticalAlignment = VerticalAlignment.Center };
            labelBox.Children.Add(info);
            g.Children.Add(labelBox);

            row.BaseName = row.Label;
            var box = new Border { Height = 35, BorderThickness = new Thickness(1), Margin = new Thickness(13, 0, 0, 0), Cursor = Cursors.Hand, Background = new SolidColorBrush() };
            Grid.SetColumn(box, 1);
            var content = new Grid { Margin = new Thickness(12, 0, 11, 0) };
            row.Index = Math.Max(0, Math.Min(row.DefaultIndex, row.Options.Length - 1));
            row.Value = new TextBlock { Text = row.Options[row.Index], FontSize = 13.8, FontWeight = FontWeights.Medium, VerticalAlignment = VerticalAlignment.Center };
            row.Tag = new TextBlock { Text = "", FontFamily = monoFont, FontSize = 7.3, FontWeight = FontWeights.Medium, Foreground = SC(Color.FromRgb(141, 143, 156)), VerticalAlignment = VerticalAlignment.Center, Margin = new Thickness(4, 0, 0, 0) };
            var vals = new StackPanel { Orientation = Orientation.Horizontal, VerticalAlignment = VerticalAlignment.Center };
            vals.Children.Add(row.Value);
            if (row.Tags != null) { row.Tag.Text = row.Tags[row.Index]; vals.Children.Add(row.Tag); Track(row.Tag, 0.95); }
            content.Children.Add(vals);
            if (row.Add)
            {
                var badge = new Border { Height = 18, HorizontalAlignment = HorizontalAlignment.Right, VerticalAlignment = VerticalAlignment.Center, BorderThickness = new Thickness(1), BorderBrush = SC(Color.FromArgb(153, 81, 155, 234)), Background = SC(Color.FromArgb(46, 51, 120, 200)), Padding = new Thickness(6, 0, 6, 0) };
                badge.Child = new TextBlock { Text = "+ ADD", FontFamily = monoFont, FontSize = 7.5, FontWeight = FontWeights.Medium, Foreground = SC(Color.FromRgb(182, 221, 255)), VerticalAlignment = VerticalAlignment.Center };
                content.Children.Add(badge);
            }
            else
            {
                row.Arrow = new Path { Data = Geometry.Parse("M0,0 L3.5,3.5 L7,0"), StrokeThickness = 1.4, StrokeStartLineCap = PenLineCap.Round, StrokeEndLineCap = PenLineCap.Round, HorizontalAlignment = HorizontalAlignment.Right, VerticalAlignment = VerticalAlignment.Center, Margin = new Thickness(0, 0, 2, 0) };
                content.Children.Add(row.Arrow);
            }
            if (!row.Add)
            {
                var popup = new Popup
                {
                    PlacementTarget = box, Placement = PlacementMode.Bottom, VerticalOffset = 2, HorizontalOffset = 0,
                    StaysOpen = false, AllowsTransparency = true, PopupAnimation = PopupAnimation.Fade
                };
                var popupBorder = new Border { Background = SC(Color.FromRgb(24, 24, 29)), BorderBrush = SC(Color.FromRgb(72, 72, 84)), BorderThickness = new Thickness(1), Padding = new Thickness(0, 3, 0, 3) };
                popupBorder.Effect = new System.Windows.Media.Effects.DropShadowEffect { Color = Colors.Black, BlurRadius = 18, ShadowDepth = 6, Direction = 270, Opacity = 0.45 };
                var popupStack = new StackPanel();
                var options = new Border[row.Options.Length];
                for (int oi = 0; oi < row.Options.Length; oi++)
                {
                    int optionIndex = oi;
                    var optText = new TextBlock { Text = row.Options[oi], FontSize = 13.2, Foreground = SC(Color.FromRgb(200, 202, 214)), VerticalAlignment = VerticalAlignment.Center };
                    var optBorder = new Border { Height = 31, Padding = new Thickness(12, 0, 12, 0), Background = Brushes.Transparent, Cursor = Cursors.Hand, Child = optText };
                    optBorder.MouseEnter += delegate { if (optionIndex != row.Index) optBorder.Background = SC(Color.FromArgb(24, 255, 255, 255)); };
                    optBorder.MouseLeave += delegate { RefreshOptionRows(row); };
                    optBorder.MouseLeftButtonDown += delegate(object s, MouseButtonEventArgs ee) { ee.Handled = true; SelectFieldOption(row, optionIndex); };
                    options[oi] = optBorder;
                    popupStack.Children.Add(optBorder);
                }
                popupBorder.Child = popupStack;
                popup.Child = popupBorder;
                row.PopupPanel = popupBorder;
                row.OptionRows = options;
                row.DropDown = popup;
                popup.Closed += delegate { if (dropdownPopup == popup) { dropdownPopup = null; dropdownField = null; } };
            }
            box.Child = content;
            box.Focusable = true;
            box.FocusVisualStyle = null;
            row.Box = box;
            fields.Add(row);
            ApplyFieldStyle(row, false);
            string label = row.Label;
            box.MouseLeftButtonDown += delegate(object s, MouseButtonEventArgs e)
            {
                e.Handled = true;
                if (row.Add) { footerStatus.Text = "NVIDIA DLSS  //  module installer is next in the migration"; return; }
                box.Focus();
                if (row.DropDown.IsOpen) row.DropDown.IsOpen = false;
                else OpenDropdown(row);
            };
            box.KeyDown += delegate(object s, KeyEventArgs e)
            {
                bool open = row.DropDown != null && row.DropDown.IsOpen;
                if (e.Key == Key.Enter || e.Key == Key.Space)
                {
                    e.Handled = true; box.Focus();
                    if (open) row.DropDown.IsOpen = false; else OpenDropdown(row);
                }
                else if (open && (e.Key == Key.Down || e.Key == Key.Up))
                {
                    e.Handled = true;
                    int n = row.Options.Length;
                    int next = (row.Index + (e.Key == Key.Down ? 1 : n - 1)) % n;
                    row.Index = next;
                    ApplyFieldValue(row, true);
                    RefreshOptionRows(row);
                }
                else if (open && e.Key == Key.Escape) { e.Handled = true; row.DropDown.IsOpen = false; }
            };
            box.MouseEnter += delegate { if (!IsFocused(row)) box.BorderBrush = SC(row.Blue ? Color.FromArgb(220, 88, 164, 238) : Color.FromRgb(110, 112, 127)); };
            box.MouseLeave += delegate { if (!IsFocused(row)) ApplyFieldBorder(row); };
            g.Children.Add(box);
            return g;
        }

        NightField focused;
        bool IsFocused(NightField row) { return row == focused; }
        void SetFocusStyle(NightField row, bool focus)
        {
            if (focus)
            {
                if (focused != null && focused != row) { var old = focused; focused = null; ApplyFieldStyle(old, false); }
                focused = row; ApplyFieldStyle(row, true);
            }
            else if (focused == row) { focused = null; ApplyFieldStyle(row, false); }
        }
        void ApplyFieldBorder(NightField row)
        {
            if (IsFocused(row)) { row.Box.BorderBrush = SC(Alpha(Mix(Theme(accentId).Top, Colors.White, 0.10f), 0.82f)); return; }
            row.Box.BorderBrush = SC(row.Blue ? Color.FromArgb(179, 75, 152, 234) : Color.FromRgb(68, 68, 77));
        }
        void ApplyFieldStyle(NightField row, bool focus)
        {
            if (focus)
            {
                row.Box.SetResourceReference(Border.BackgroundProperty, "FieldFocusGrad");
                row.Box.BorderBrush = SC(Alpha(Mix(Theme(accentId).Top, Colors.White, 0.10f), 0.82f));
                row.Value.Foreground = SC(Color.FromRgb(241, 242, 246));
                if (row.Arrow != null) { row.Arrow.Stroke = Brushes.White; }
            }
            else
            {
                row.Box.SetResourceReference(Border.BackgroundProperty, row.Blue ? "FieldBlueGrad" : "FieldGrad");
                row.Box.BorderBrush = SC(row.Blue ? Color.FromArgb(179, 75, 152, 234) : Color.FromRgb(68, 68, 77));
                row.Value.Foreground = SC(row.Muted ? Color.FromRgb(192, 194, 207) : Color.FromRgb(241, 242, 246));
                if (row.Arrow != null) row.Arrow.Stroke = SC(row.Blue ? Color.FromRgb(180, 220, 255) : Color.FromArgb(204, 196, 198, 210));
            }
        }

        // A real dropdown: the dark list opens under the field, the selected row is marked, the
        // mouse and Up/Down/Enter/Escape work, and clicking elsewhere closes it (StaysOpen=false).
        void OpenDropdown(NightField row)
        {
            if (row.Add || row.DropDown == null) return;
            if (dropdownPopup != null && dropdownPopup.IsOpen) dropdownPopup.IsOpen = false;
            SetFocusStyle(row, true);
            row.PopupPanel.Width = Math.Max(160, row.Box.ActualWidth);
            dropdownPopup = row.DropDown; dropdownField = row;
            RefreshOptionRows(row);
            row.DropDown.IsOpen = true;
        }

        void SelectFieldOption(NightField row, int index)
        {
            row.Index = index;
            ApplyFieldValue(row, false);
            row.DropDown.IsOpen = false;
            SetFocusStyle(row, true);
            row.Box.Focus();
        }

        void ApplyFieldValue(NightField row, bool live)
        {
            row.Value.Text = row.Options[row.Index];
            if (row.Tags != null) { row.Tag.Text = row.Tags[row.Index]; Track(row.Tag, 0.95); }
            if (!string.IsNullOrEmpty(row.Key) && row.Values != null && settings != null)
            {
                bool saved = settings.Put(row.Key, row.Values[row.Index]);
                RefreshPlaySummary();
                footerStatus.Text = row.BaseName.ToUpperInvariant() + "  //  " + row.Options[row.Index] + (saved ? "  — saved" : "  — settings not saved");
            }
            else footerStatus.Text = row.BaseName.ToUpperInvariant() + "  //  " + row.Options[row.Index];
        }

        void RefreshOptionRows(NightField row)
        {
            if (row.OptionRows == null) return;
            var t = Theme(accentId);
            for (int i = 0; i < row.OptionRows.Length; i++)
            {
                bool sel = i == row.Index;
                row.OptionRows[i].Background = sel ? SC(Color.FromArgb(46, t.Top.R, t.Top.G, t.Top.B)) : Brushes.Transparent;
                var text = row.OptionRows[i].Child as TextBlock;
                if (text != null)
                {
                    text.Foreground = SC(sel ? Colors.White : Color.FromRgb(200, 202, 214));
                    text.FontWeight = sel ? FontWeights.SemiBold : FontWeights.Normal;
                }
            }
        }

        // ---------------------------------------------------------------- pages / actions
        public void ShowPage(string key)
        {
            if (key != "play" && key != "display") return;
            currentPage = key;
            bool disp = key == "display";
            if (dropdownPopup != null) dropdownPopup.IsOpen = false;
            LayoutBackdrop(disp);
            playPage.Visibility = disp ? Visibility.Collapsed : Visibility.Visible;
            displayPage.Visibility = disp ? Visibility.Visible : Visibility.Collapsed;
            sheetValue.Text = disp ? "02 — DISPLAY" : "01 — START";
            footerStatus.Text = disp ? "Display sheet · 12 settings" : "Launch files verified";
            foreach (var n in navs)
            {
                bool on = n.Key == key;
                if (on)
                {
                    n.Slab.SetResourceReference(Shape.FillProperty, "NavGradBrush");
                    n.Slab.Effect = new System.Windows.Media.Effects.DropShadowEffect { Color = Theme(accentId).Top, BlurRadius = 14, ShadowDepth = 0, Opacity = 0.30 };
                    n.Label.SetResourceReference(TextBlock.ForegroundProperty, "InkOnAccentBrush");
                    n.Num.SetResourceReference(TextBlock.ForegroundProperty, "InkOnAccentBrush");
                    n.Num.Opacity = 0.78;
                }
                else
                {
                    n.Slab.Fill = Brushes.Transparent;
                    n.Slab.Effect = null;
                    n.Label.Foreground = SC(Color.FromRgb(154, 155, 165));
                    n.Num.Foreground = SC(Color.FromRgb(104, 106, 117));
                    n.Num.Opacity = 1;
                }
            }
        }

        void LayoutBackdrop(bool display)
        {
            // Play: right -155 / top 136 / width 950 / rotate -3 / opacity .67 with a left fade.
            // Display: right -360 / top 92 / width 900 / rotate +8 / opacity .38 with a radial fade.
            if (display)
            {
                Canvas.SetLeft(trackLayer, 1210 + 360 - 900); Canvas.SetTop(trackLayer, 92);
                trackLayer.Width = 900; trackLayer.Height = 720.0 * 900.0 / 1320.0;
                var xf = new TransformGroup();
                xf.Children.Add(new ScaleTransform(900.0 / 1320.0, 900.0 / 1320.0));
                xf.Children.Add(new RotateTransform(8));
                trackLayer.RenderTransform = xf;
                trackLayer.Opacity = 0.38;
                var mask = new RadialGradientBrush { GradientOrigin = new Point(0.5, 0.5), Center = new Point(0.5, 0.5), RadiusX = 0.5, RadiusY = 0.5 };
                mask.GradientStops.Add(new GradientStop(Color.FromArgb(255, 0, 0, 0), 0.25));
                mask.GradientStops.Add(new GradientStop(Color.FromArgb(191, 0, 0, 0), 0.62));
                mask.GradientStops.Add(new GradientStop(Color.FromArgb(0, 0, 0, 0), 1));
                trackLayer.OpacityMask = mask;
                bigFiveBox.Width = 474; bigFiveBox.Height = 522; bigFiveBox.Margin = new Thickness(0, -86, 20, 0);
                bigFive.Stroke = SC(Color.FromArgb(19, 255, 255, 255)); bigFive.StrokeThickness = 1.3;
            }
            else
            {
                Canvas.SetLeft(trackLayer, 1210 - 155 - 950); Canvas.SetTop(trackLayer, 136);
                trackLayer.Width = 950; trackLayer.Height = 720.0 * 950.0 / 1320.0;
                var xf = new TransformGroup();
                xf.Children.Add(new ScaleTransform(950.0 / 1320.0, 950.0 / 1320.0));
                xf.Children.Add(new RotateTransform(-3));
                trackLayer.RenderTransform = xf;
                trackLayer.Opacity = 0.67;
                var mask = new LinearGradientBrush { StartPoint = new Point(0, 0.5), EndPoint = new Point(1, 0.5) };
                mask.GradientStops.Add(new GradientStop(Color.FromArgb(0, 0, 0, 0), 0));
                mask.GradientStops.Add(new GradientStop(Color.FromArgb(77, 0, 0, 0), 0.09));
                mask.GradientStops.Add(new GradientStop(Color.FromArgb(255, 0, 0, 0), 0.26));
                mask.GradientStops.Add(new GradientStop(Color.FromArgb(255, 0, 0, 0), 1));
                trackLayer.OpacityMask = mask;
                bigFiveBox.Width = 590; bigFiveBox.Height = 650; bigFiveBox.Margin = new Thickness(0, -98, 20, 0);
                bigFive.Stroke = SC(Color.FromArgb(18, 255, 255, 255)); bigFive.StrokeThickness = 1.5;
            }
        }

        void ResetPage()
        {
            if (currentPage == "display")
            {
                if (dropdownPopup != null) dropdownPopup.IsOpen = false;
                LoadFieldSettings();
                RefreshPlaySummary();
                foreach (var f in fields) RefreshOptionRows(f);
                focused = null;
                if (fields.Count > 3) SetFocusStyle(fields[3], true);
                footerStatus.Text = "Display sheet  //  reloaded from settings.bat";
            }
            else
            {
                ApplyAccent("red", true);
                footerStatus.Text = "Launch sheet  //  accent reset to A-Spec Red";
            }
        }

        void TryPlay()
        {
            string gt5 = System.IO.Path.Combine(root, "GT5");
            string exe = System.IO.Path.Combine(gt5, "build", "gt5.exe");
            string elf = System.IO.Path.Combine(gt5, "input", "EBOOT.elf");
            string vol = System.IO.Path.Combine(gt5, "vfs", "PS3_GAME", "USRDIR", "GT.VOL");
            string bat = System.IO.Path.Combine(gt5, "play.bat");
            if (!File.Exists(exe) || !File.Exists(elf) || !File.Exists(vol) || !File.Exists(bat))
            {
                footerStatus.Text = "Play  //  game build not found in this copy — run the installer or build first";
                return;
            }
            try
            {
                if (settings != null && settings.Available)
                {
                    // Catch a settings change that could not be written at click time.
                    settings.Put("GT5_LAUNCHER_ACCENT", accentId);
                }
                var psi = new ProcessStartInfo("cmd.exe", "/c \"\"" + bat + "\"\"");
                psi.WorkingDirectory = gt5; psi.UseShellExecute = false; psi.CreateNoWindow = true;
                psi.WindowStyle = ProcessWindowStyle.Hidden;
                Process.Start(psi);
                footerStatus.Text = "Game is starting…";
                if (settings != null && settings.Get("GT5_LAUNCHER_HIDE") == "1") Window.WindowState = WindowState.Minimized;
            }
            catch (Exception ex) { footerStatus.Text = "Play  //  " + ex.Message; }
        }

        void TopBarMouseDown(object sender, MouseButtonEventArgs e)
        {
            if (e.ClickCount == 2) { ToggleMaximize(); e.Handled = true; return; }
            if (e.LeftButton == MouseButtonState.Pressed) { try { Window.DragMove(); } catch { } }
        }
        void ToggleMaximize()
        {
            Window.WindowState = Window.WindowState == WindowState.Maximized ? WindowState.Normal : WindowState.Maximized;
        }
        void UpdateMaxGlyph()
        {
            var tb = maxBtn.Child as TextBlock;
            if (tb != null) tb.Text = Window.WindowState == WindowState.Maximized ? "❐" : "□";
        }

        // ---------------------------------------------------------------- headless screenshot aid
        public void OpenDropdownForRender(int fieldIndex)
        {
            ShowPage("display");
            if (fieldIndex >= 0 && fieldIndex < fields.Count)
            {
                Window.UpdateLayout();
                OpenDropdown(fields[fieldIndex]);
            }
        }

        public void SelectFieldForRender(int fieldIndex, int optionIndex)
        {
            ShowPage("display");
            if (fieldIndex < 0 || fieldIndex >= fields.Count) return;
            var f = fields[fieldIndex];
            if (optionIndex < 0 || optionIndex >= f.Options.Length) return;
            f.Index = optionIndex;
            ApplyFieldValue(f, false);
            RefreshOptionRows(f);
        }

        public void RenderPng(string path)
        {
            Design.UpdateLayout();
            var bmp = new RenderTargetBitmap(1440, 900, 96, 96, PixelFormats.Pbgra32);
            bmp.Render(Design);
            var enc = new PngBitmapEncoder();
            enc.Frames.Add(BitmapFrame.Create(bmp));
            string dir = System.IO.Path.GetDirectoryName(System.IO.Path.GetFullPath(path));
            if (!Directory.Exists(dir)) Directory.CreateDirectory(dir);
            using (var fs = File.Create(path)) enc.Save(fs);
            if (dropdownPopup != null && dropdownPopup.IsOpen && dropdownField != null && dropdownField.PopupPanel != null)
            {
                var panel = dropdownField.PopupPanel;
                panel.UpdateLayout();
                int pw = Math.Max(1, (int)Math.Ceiling(panel.ActualWidth));
                int ph = Math.Max(1, (int)Math.Ceiling(panel.ActualHeight));
                var popupShot = new RenderTargetBitmap(pw, ph, 96, 96, PixelFormats.Pbgra32);
                popupShot.Render(panel);
                var pe = new PngBitmapEncoder(); pe.Frames.Add(BitmapFrame.Create(popupShot));
                using (var fs = File.Create(System.IO.Path.Combine(dir, System.IO.Path.GetFileNameWithoutExtension(path) + "-popup.png"))) pe.Save(fs);
            }
        }
    }
}

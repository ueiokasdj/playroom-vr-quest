// SPDX-License-Identifier: GPL-2.0-or-later
package org.retroden.playroom.tv;

import android.app.Activity;
import android.content.SharedPreferences;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.StateListDrawable;
import android.net.wifi.WifiManager;
import android.os.Bundle;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.Looper;
import android.os.SystemClock;
import android.text.InputType;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.view.inputmethod.EditorInfo;
import android.widget.Button;
import android.widget.EditText;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.AdapterView;
import android.widget.ArrayAdapter;
import android.widget.ScrollView;
import android.widget.Spinner;
import android.widget.TextView;

import org.json.JSONArray;
import org.json.JSONObject;

import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/**
 * The TV of PlayRoom VR: finds the headset on the Wi-Fi, shows the game's TV picture, and
 * plays the gamepads of this device as players in front of the TV.
 */
public final class MainActivity extends Activity implements SurfaceHolder.Callback {
    private static final int[] PLAYER_COLORS = {0xff3b82f6, 0xffef4444, 0xff22c55e, 0xffec4899};
    private static final int L3 = 0x2, R3 = 0x4, OPTIONS = 0x8, UP = 0x10, RIGHT = 0x20,
            DOWN = 0x40, LEFT = 0x80, L2 = 0x100, R2 = 0x200, L1 = 0x400, R1 = 0x800,
            TRIANGLE = 0x1000, CIRCLE = 0x2000, CROSS = 0x4000, SQUARE = 0x8000,
            TOUCHPAD = 0x100000;

    private final Handler ui = new Handler(Looper.getMainLooper());
    private HandlerThread netThread;
    private Handler net;
    private WifiManager.MulticastLock multicastLock;
    private final Discovery discovery = new Discovery();

    // --- views
    private FrameLayout root;
    private SurfaceView surfaceView;
    private TextView message;
    private LinearLayout bar;
    private TextView barTitle;
    private LinearLayout chips;
    private TextView stats;
    private TextView badge;
    private ScrollView playersPanel;
    private LinearLayout playersList;
    private LinearLayout finder;
    private LinearLayout foundList;

    // --- connection
    private final Map<String, String> found = new LinkedHashMap<>(); // "address:port" -> name
    private WsClient client;
    private String host;
    private int port;
    private String hostName = "";
    private boolean userLeft;
    private int failures;
    private volatile VideoPlayer player;
    private volatile boolean surfaceReady;
    private volatile int pendingWidth, pendingHeight;
    private String prefix = "";
    /** The game's sound, as the headset sends it. */
    private final SoundPlayer sound = new SoundPlayer();
    /** Which player this device is (0-3), as the headset says; -1 while it is none. */
    private int seat = -1;
    private JSONObject roster;
    private volatile long lastPicture;
    private volatile int frames;
    private volatile long bytes;
    private long lastKeyRequest;

    // --- gamepads of this device
    private static final class Pad {
        final int id;
        final String name;
        int keys, hat;
        float lx, ly, rx, ry, l2, r2;
        boolean nameSent;
        int rightXAxis = MotionEvent.AXIS_Z, rightYAxis = MotionEvent.AXIS_RZ;

        Pad(int id, InputDevice device) {
            this.id = id;
            this.name = device.getName();
            if (device.getMotionRange(MotionEvent.AXIS_Z) == null
                    && device.getMotionRange(MotionEvent.AXIS_RX) != null) {
                rightXAxis = MotionEvent.AXIS_RX;
                rightYAxis = MotionEvent.AXIS_RY;
            }
        }
    }

    private final Map<Integer, Pad> pads = new HashMap<>();
    private int nextPadId;

    // ------------------------------------------------------------------------------------------

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        buildViews();
        setContentView(root);
        hideSystemBars();
        netThread = new HandlerThread("tv-net");
        netThread.start();
        net = new Handler(netThread.getLooper());
        WifiManager wifi = getApplicationContext().getSystemService(WifiManager.class);
        if (wifi != null) {
            multicastLock = wifi.createMulticastLock("playroom-tv");
            multicastLock.setReferenceCounted(false);
        }
        showFinder("Looking for your Quest on this Wi-Fi…\nStart PlayRoom VR Host in the headset.");
        net.post(this::sendPadsLoop);
        ui.post(this::tickStats);
    }

    @Override
    protected void onResume() {
        super.onResume();
        if (multicastLock != null) {
            multicastLock.acquire();
        }
        discovery.start((address, p, name) -> ui.post(() -> onFound(address, p, name)));
        if (host != null && client == null) {
            connect(host, port, hostName);
        }
    }

    @Override
    protected void onPause() {
        super.onPause();
        discovery.stop();
        if (multicastLock != null && multicastLock.isHeld()) {
            multicastLock.release();
        }
        disconnect();
    }

    @Override
    protected void onDestroy() {
        super.onDestroy();
        netThread.quitSafely();
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) {
            hideSystemBars();
        }
    }

    @SuppressWarnings("deprecation")
    private void hideSystemBars() {
        if (android.os.Build.VERSION.SDK_INT >= 30) {
            WindowInsetsController controller = getWindow().getInsetsController();
            if (controller != null) {
                controller.hide(WindowInsets.Type.systemBars());
                controller.setSystemBarsBehavior(
                        WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
            }
        } else {
            getWindow().getDecorView().setSystemUiVisibility(View.SYSTEM_UI_FLAG_FULLSCREEN
                    | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                    | View.SYSTEM_UI_FLAG_LAYOUT_STABLE);
        }
    }

    // --- views --------------------------------------------------------------------------------

    private int dp(float value) {
        return Math.round(TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, value,
                getResources().getDisplayMetrics()));
    }

    private TextView text(float size, int color) {
        TextView view = new TextView(this);
        view.setTextSize(TypedValue.COMPLEX_UNIT_SP, size);
        view.setTextColor(color);
        return view;
    }

    private static StateListDrawable buttonBackground(int fill) {
        GradientDrawable normal = new GradientDrawable();
        normal.setColor(fill);
        normal.setCornerRadius(18);
        normal.setStroke(2, 0x33ffffff);
        GradientDrawable focused = new GradientDrawable();
        focused.setColor(fill);
        focused.setCornerRadius(18);
        focused.setStroke(6, Color.WHITE);
        StateListDrawable states = new StateListDrawable();
        states.addState(new int[] {android.R.attr.state_focused}, focused);
        states.addState(new int[] {android.R.attr.state_pressed}, focused);
        states.addState(new int[] {}, normal);
        return states;
    }

    private Button button(String label, int fill, View.OnClickListener click) {
        Button button = new Button(this);
        button.setText(label);
        button.setAllCaps(false);
        button.setTextColor(Color.WHITE);
        button.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15);
        button.setBackground(buttonBackground(fill));
        button.setPadding(dp(12), dp(6), dp(12), dp(6));
        button.setMinWidth(0);
        button.setMinimumWidth(0);
        button.setMinHeight(0);
        button.setMinimumHeight(dp(40));
        button.setFocusable(true);
        button.setOnClickListener(click);
        return button;
    }

    private void buildViews() {
        root = new FrameLayout(this);
        root.setBackgroundColor(Color.BLACK);

        surfaceView = new SurfaceView(this);
        surfaceView.getHolder().addCallback(this);
        root.addView(surfaceView, new FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT, Gravity.CENTER));
        root.addOnLayoutChangeListener((v, l, t, r, b, ol, ot, or, ob) -> fitPicture());

        message = text(20, 0xffcccccc);
        message.setGravity(Gravity.CENTER);
        message.setPadding(dp(24), dp(24), dp(24), dp(24));
        root.addView(message, new FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT, Gravity.CENTER));

        bar = new LinearLayout(this);
        bar.setOrientation(LinearLayout.HORIZONTAL);
        bar.setGravity(Gravity.CENTER_VERTICAL);
        bar.setPadding(dp(16), dp(10), dp(16), dp(10));
        bar.setBackgroundColor(0x99000000);
        barTitle = text(17, Color.WHITE);
        barTitle.setTypeface(Typeface.DEFAULT_BOLD);
        bar.addView(barTitle, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1));
        chips = new LinearLayout(this);
        bar.addView(chips);
        stats = text(13, 0xffaaaaaa);
        stats.setPadding(dp(12), 0, dp(12), 0);
        bar.addView(stats);
        sound.setMuted(getPreferences(MODE_PRIVATE).getBoolean("muted", false));
        Button soundButton = button(sound.isMuted() ? "Sound off" : "Sound on", 0x33ffffff, null);
        soundButton.setOnClickListener(v -> {
            sound.setMuted(!sound.isMuted());
            getPreferences(MODE_PRIVATE).edit().putBoolean("muted", sound.isMuted()).apply();
            soundButton.setText(sound.isMuted() ? "Sound off" : "Sound on");
        });
        bar.addView(soundButton);
        bar.addView(button("Players", 0x33ffffff, v -> togglePlayers()));
        bar.addView(button("Headsets", 0x33ffffff, v -> {
            userLeft = true;
            disconnect();
            host = null;
            showFinder("Pick your Quest, or type its address.");
        }));
        badge = text(15, Color.WHITE);
        badge.setTypeface(Typeface.DEFAULT_BOLD);
        badge.setPadding(dp(12), dp(5), dp(12), dp(5));
        badge.setVisibility(View.GONE);
        FrameLayout.LayoutParams badgeParams = new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT,
                Gravity.BOTTOM | Gravity.START);
        badgeParams.setMargins(dp(12), dp(12), dp(12), dp(12));
        root.addView(badge, badgeParams);
        root.addView(bar, new FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT, Gravity.TOP));

        playersPanel = new ScrollView(this);
        GradientDrawable panelBackground = new GradientDrawable();
        panelBackground.setColor(0xee141414);
        panelBackground.setCornerRadius(dp(12));
        panelBackground.setStroke(2, 0xff333333);
        playersPanel.setBackground(panelBackground);
        playersList = new LinearLayout(this);
        playersList.setOrientation(LinearLayout.VERTICAL);
        playersList.setPadding(dp(16), dp(14), dp(16), dp(14));
        playersPanel.addView(playersList);
        FrameLayout.LayoutParams panelParams = new FrameLayout.LayoutParams(dp(560),
                ViewGroup.LayoutParams.WRAP_CONTENT, Gravity.TOP | Gravity.END);
        panelParams.setMargins(dp(12), dp(64), dp(12), dp(12));
        playersPanel.setVisibility(View.GONE);
        root.addView(playersPanel, panelParams);

        finder = new LinearLayout(this);
        finder.setOrientation(LinearLayout.VERTICAL);
        finder.setGravity(Gravity.CENTER_HORIZONTAL);
        finder.setPadding(dp(24), dp(24), dp(24), dp(24));
        TextView title = text(28, Color.WHITE);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        title.setText("PlayRoom VR TV");
        title.setGravity(Gravity.CENTER);
        finder.addView(title);
        foundList = new LinearLayout(this);
        foundList.setOrientation(LinearLayout.VERTICAL);
        foundList.setGravity(Gravity.CENTER_HORIZONTAL);
        foundList.setPadding(0, dp(16), 0, dp(16));
        finder.addView(foundList);
        LinearLayout manual = new LinearLayout(this);
        manual.setGravity(Gravity.CENTER);
        EditText address = new EditText(this);
        address.setHint("Quest address, e.g. 192.168.1.20");
        address.setHintTextColor(0xff777777);
        address.setTextColor(Color.WHITE);
        address.setSingleLine(true);
        address.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_URI);
        address.setImeOptions(EditorInfo.IME_ACTION_GO);
        address.setText(getPreferences(MODE_PRIVATE).getString("manual", ""));
        Runnable go = () -> {
            String typed = address.getText().toString().trim().replaceFirst("^https?://", "");
            typed = typed.replaceAll("/.*$", "");
            if (typed.isEmpty()) {
                return;
            }
            int colon = typed.lastIndexOf(':');
            int typedPort = 47914;
            if (colon > 0) {
                try {
                    typedPort = Integer.parseInt(typed.substring(colon + 1));
                } catch (NumberFormatException e) {
                    return;
                }
                typed = typed.substring(0, colon);
            }
            getPreferences(MODE_PRIVATE).edit().putString("manual", address.getText().toString())
                    .apply();
            userLeft = false;
            connect(typed, typedPort, typed);
        };
        address.setOnEditorActionListener((v, action, event) -> {
            go.run();
            return true;
        });
        manual.addView(address, new LinearLayout.LayoutParams(dp(300), ViewGroup.LayoutParams.WRAP_CONTENT));
        manual.addView(button("Connect", 0xff2563eb, v -> go.run()));
        finder.addView(manual);
        TextView hint = text(14, 0xff999999);
        hint.setGravity(Gravity.CENTER);
        hint.setPadding(0, dp(16), 0, 0);
        hint.setText("The headset shows its address while the game starts (TV mode).\n"
                + "Gamepads paired to this device play as the players in front of the TV.");
        finder.addView(hint);
        ScrollView finderScroll = new ScrollView(this);
        finderScroll.setFillViewport(true);
        finderScroll.addView(finder);
        finder.setLayoutParams(new FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT, Gravity.CENTER));
        root.addView(finderScroll, new FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT));
        finder.setTag(finderScroll);

        root.setOnClickListener(v -> {
            bar.setVisibility(bar.getVisibility() == View.VISIBLE ? View.GONE : View.VISIBLE);
        });
    }

    private View finderView() {
        return (View) finder.getTag();
    }

    private void showFinder(String text) {
        badge.setVisibility(View.GONE);
        finderView().setVisibility(View.VISIBLE);
        bar.setVisibility(View.GONE);
        playersPanel.setVisibility(View.GONE);
        message.setText(text);
        message.setVisibility(View.VISIBLE);
        renderFound();
    }

    private void showTv() {
        finderView().setVisibility(View.GONE);
        bar.setVisibility(View.VISIBLE);
    }

    private void renderFound() {
        foundList.removeAllViews();
        for (Map.Entry<String, String> entry : found.entrySet()) {
            String key = entry.getKey();
            int colon = key.lastIndexOf(':');
            String address = key.substring(0, colon);
            int p = Integer.parseInt(key.substring(colon + 1));
            String name = entry.getValue();
            Button button = button(name + "  ·  " + address, 0xff2563eb, v -> {
                userLeft = false;
                connect(address, p, name);
            });
            LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            params.setMargins(0, dp(6), 0, dp(6));
            foundList.addView(button, params);
        }
        if (found.isEmpty()) {
            TextView none = text(16, 0xffaaaaaa);
            none.setText("No headset found yet…");
            foundList.addView(none);
        } else if (foundList.getChildCount() > 0) {
            foundList.getChildAt(0).requestFocus();
        }
    }

    private void fitPicture() {
        int width = player != null && player.width() > 0 ? player.width() : 16;
        int height = player != null && player.height() > 0 ? player.height() : 9;
        int rootWidth = root.getWidth(), rootHeight = root.getHeight();
        if (rootWidth == 0 || rootHeight == 0) {
            return;
        }
        int w = rootWidth, h = rootWidth * height / width;
        if (h > rootHeight) {
            h = rootHeight;
            w = rootHeight * width / height;
        }
        ViewGroup.LayoutParams params = surfaceView.getLayoutParams();
        if (params.width != w || params.height != h) {
            params.width = w;
            params.height = h;
            surfaceView.setLayoutParams(params);
        }
    }

    // --- surface ------------------------------------------------------------------------------

    @Override
    public void surfaceCreated(SurfaceHolder holder) {
        surfaceReady = true;
        if (pendingWidth > 0) {
            int w = pendingWidth, h = pendingHeight;
            net.post(() -> startVideo(w, h));
        }
    }

    @Override
    public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {}

    @Override
    public void surfaceDestroyed(SurfaceHolder holder) {
        surfaceReady = false;
        VideoPlayer current = player;
        if (current != null) {
            current.stop();
        }
        player = null;
    }

    private void startVideo(int width, int height) {
        pendingWidth = width;
        pendingHeight = height;
        if (!surfaceReady) {
            return;
        }
        if (player == null) {
            player = new VideoPlayer(surfaceView.getHolder().getSurface(), new VideoPlayer.Listener() {
                @Override
                public void onPicture() {
                    frames++;
                    if (lastPicture == 0) {
                        ui.post(() -> message.setVisibility(View.GONE));
                    }
                    lastPicture = SystemClock.elapsedRealtime();
                }

                @Override
                public void onError(String why) {
                    ui.post(() -> {
                        message.setText(why);
                        message.setVisibility(View.VISIBLE);
                    });
                }
            });
        }
        player.start(width, height);
        ui.post(this::fitPicture);
        requestKey();
    }

    // --- connection ---------------------------------------------------------------------------

    private void onFound(String address, int p, String name) {
        String key = address + ":" + p;
        boolean added = !found.containsKey(key);
        found.put(key, name);
        if (finderView().getVisibility() == View.VISIBLE && added) {
            renderFound();
        }
        // The headset is found: watch it, unless the player chose to look elsewhere.
        if (client == null && !userLeft && host == null) {
            String last = getPreferences(MODE_PRIVATE).getString("last", "");
            if (found.size() == 1 || key.equals(last)) {
                connect(address, p, name);
            }
        }
    }

    private void connect(String address, int p, String name) {
        disconnect();
        host = address;
        port = p;
        hostName = name;
        getPreferences(MODE_PRIVATE).edit().putString("last", address + ":" + p).apply();
        showTv();
        message.setText("Connecting to " + name + "…");
        message.setVisibility(View.VISIBLE);
        barTitle.setText("PlayRoom VR TV · " + name);
        final WsClient socket = new WsClient();
        client = socket;
        lastPicture = 0;
        synchronized (pads) {
            for (Pad pad : pads.values()) {
                pad.nameSent = false;
            }
        }
        socket.connect(address, p, new WsClient.Listener() {
            @Override
            public void onBinary(byte[] data) {
                onMessage(socket, data);
            }

            @Override
            public void onText(String text) {
                try {
                    JSONObject json = new JSONObject(text);
                    ui.post(() -> onJson(json));
                } catch (Exception e) {
                    // Not for us.
                }
            }

            @Override
            public void onClosed(String why) {
                ui.post(() -> MainActivity.this.onClosed(socket, why));
            }
        });
    }

    private void disconnect() {
        WsClient current = client;
        client = null;
        if (current != null) {
            current.close();
        }
        pendingWidth = 0;
        seat = -1;
        sound.stop();
        net.post(() -> {
            if (player != null) {
                player.stop();
            }
        });
    }

    private void onClosed(WsClient socket, String why) {
        if (socket != client) {
            return;
        }
        client = null;
        lastPicture = 0;
        if (player != null) {
            VideoPlayer current = player;
            net.post(current::stop);
        }
        if (host == null || userLeft || isFinishing()) {
            return;
        }
        failures++;
        message.setText("Lost " + hostName + " (" + why + "). Trying again…");
        message.setVisibility(View.VISIBLE);
        String h = host, name = hostName;
        int p = port;
        if (failures > 5 && found.size() != 1) {
            failures = 0;
            host = null;
            showFinder("Could not reach " + name + ". Pick your Quest, or type its address.");
            return;
        }
        ui.postDelayed(() -> {
            if (client == null && h.equals(host) && !userLeft) {
                connect(h, p, name);
            }
        }, 2000);
    }

    /** On the socket's thread. */
    private void onMessage(WsClient socket, byte[] data) {
        if (data.length == 0 || socket != client) {
            return;
        }
        if (data[0] == 0x01 && data.length >= 5) {
            int width = (data[1] & 0xff) << 8 | (data[2] & 0xff);
            int height = (data[3] & 0xff) << 8 | (data[4] & 0xff);
            failures = 0;
            net.post(() -> startVideo(width, height));
        } else if (data[0] == 0x02 && data.length > 10) {
            boolean key = (data[1] & 1) != 0;
            long time = 0;
            for (int i = 2; i < 10; i++) {
                time = time << 8 | (data[i] & 0xff);
            }
            bytes += data.length;
            VideoPlayer current = player;
            if (current == null || !current.feed(data, 10, data.length - 10, key, time)) {
                requestKey();
            }
        } else if (data[0] == 0x03 && data.length > 9) {
            bytes += data.length;
            sound.feed(data, 9, data.length - 9);
        }
    }

    private void requestKey() {
        long now = SystemClock.elapsedRealtime();
        WsClient socket = client;
        if (socket == null || now - lastKeyRequest < 500) {
            return;
        }
        lastKeyRequest = now;
        net.post(() -> socket.sendBinary(new byte[] {0x13}));
    }

    private void onJson(JSONObject json) {
        String type = json.optString("type");
        if (type.equals("you")) {
            prefix = json.optString("prefix");
            seat = json.optInt("seat", -1);
            renderPlayers();
        } else if (type.equals("players")) {
            roster = json;
            renderPlayers();
        }
    }

    // --- players ------------------------------------------------------------------------------

    private void togglePlayers() {
        boolean open = playersPanel.getVisibility() != View.VISIBLE;
        playersPanel.setVisibility(open ? View.VISIBLE : View.GONE);
        if (open) {
            bar.setVisibility(View.VISIBLE);
            renderPlayers();
            View first = playersList.findFocus() != null ? playersList.findFocus()
                    : firstButton(playersList);
            if (first != null) {
                first.requestFocus();
            }
        }
    }

    private static View firstButton(ViewGroup group) {
        for (int i = 0; i < group.getChildCount(); i++) {
            View child = group.getChildAt(i);
            if (child instanceof Button || child instanceof Spinner) {
                return child;
            }
            if (child instanceof ViewGroup) {
                View found = firstButton((ViewGroup) child);
                if (found != null) {
                    return found;
                }
            }
        }
        return null;
    }

    private boolean mine(JSONObject c) {
        return !prefix.isEmpty() && c.optString("key").startsWith(prefix);
    }

    private String label(JSONObject c) {
        String device = c.optBoolean("local") ? "on the Quest" : mine(c) ? "this device"
                : c.optString("device");
        return c.optString("name") + (device.isEmpty() ? "" : " · " + device);
    }

    private void moveTo(int player) {
        WsClient socket = client;
        if (socket != null) {
            net.post(() -> socket.sendBinary(new byte[] {0x16, (byte) player}));
        }
    }

    private void renderPlayers() {
        chips.removeAllViews();
        if (roster == null) {
            return;
        }
        JSONArray controllers = roster.optJSONArray("controllers");
        if (controllers == null) {
            controllers = new JSONArray();
        }
        List<JSONObject> list = new ArrayList<>();
        for (int i = 0; i < controllers.length(); i++) {
            list.add(controllers.optJSONObject(i));
        }
        list.sort((a, b) -> {
            int pa = a.optInt("player", -1), pb = b.optInt("player", -1);
            return pa < 0 && pb >= 0 ? 1 : pb < 0 && pa >= 0 ? -1 : Integer.compare(pa, pb);
        });
        // Which player this device is: always in view (the badge), and at the top of the list.
        JSONArray seats = roster.optJSONArray("seats");
        JSONObject held = null;
        for (JSONObject c : list) {
            if (seat >= 0 && c.optInt("player", -1) == seat) {
                held = c;
            }
        }
        int youColor = seat >= 0 && seat < 4 ? PLAYER_COLORS[seat] : 0xff333333;
        badge.setText(seat >= 0 ? "You: Player " + (seat + 1) : "You: watching");
        GradientDrawable badgeShape = new GradientDrawable();
        badgeShape.setColor(youColor);
        badgeShape.setCornerRadius(dp(14));
        badgeShape.setStroke(dp(2), 0x88ffffff);
        badge.setBackground(badgeShape);
        badge.setVisibility(client != null ? View.VISIBLE : View.GONE);
        for (JSONObject c : list) {
            int p = c.optInt("player", -1);
            if (p >= 0 && p < 4) {
                TextView chip = text(12, Color.WHITE);
                chip.setText("P" + (p + 1) + " " + c.optString("name"));
                chip.setPadding(dp(8), dp(3), dp(8), dp(3));
                GradientDrawable shape = new GradientDrawable();
                shape.setColor(PLAYER_COLORS[p]);
                shape.setCornerRadius(dp(10));
                chip.setBackground(shape);
                LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(
                        ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
                params.setMargins(dp(3), 0, dp(3), 0);
                chips.addView(chip, params);
            }
        }
        if (playersPanel.getVisibility() != View.VISIBLE) {
            return;
        }
        View focused = playersList.findFocus();
        Object focusedTag = focused != null ? focused.getTag() : null;
        playersList.removeAllViews();
        TextView title = text(18, Color.WHITE);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        title.setText("Players");
        playersList.addView(title);
        TextView banner = text(20, Color.WHITE);
        banner.setTypeface(Typeface.DEFAULT_BOLD);
        banner.setText(seat >= 0 ? "You are Player " + (seat + 1) + (held != null
                ? " · " + held.optString("name") : " · pick your controller below")
                : "You are watching: every player place is taken");
        banner.setPadding(dp(12), dp(8), dp(12), dp(8));
        GradientDrawable bannerShape = new GradientDrawable();
        bannerShape.setColor(youColor);
        bannerShape.setCornerRadius(dp(10));
        banner.setBackground(bannerShape);
        LinearLayout.LayoutParams bannerParams = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        bannerParams.setMargins(0, dp(8), 0, dp(4));
        playersList.addView(banner, bannerParams);
        TextView hint = text(13, 0xff999999);
        hint.setText("This device is one player. Pick its controller from the free ones: those "
                + "paired to the Quest (gamepads, and Touch when the VR player uses a gamepad) and "
                + "those on this device. You change only your own player. The VR player is player "
                + "1; their controller is chosen in the headset before the game starts. Back or ○ "
                + "closes this.");
        hint.setPadding(0, dp(2), 0, dp(10));
        playersList.addView(hint);
        View refocus = null;
        List<JSONObject> free = new ArrayList<>();
        for (JSONObject c : list) {
            if (c.optInt("player", -1) < 0 && !c.optString("key").equals("headset")
                    && (c.optBoolean("local") || mine(c))) {
                free.add(c);
            }
        }
        for (int p = 0; p < 4; p++) {
            final int player = p;
            JSONObject holder = null;
            for (JSONObject c : list) {
                if (c.optInt("player", -1) == p) {
                    holder = c;
                }
            }
            LinearLayout row = new LinearLayout(this);
            row.setGravity(Gravity.CENTER_VERTICAL);
            row.setPadding(dp(6), dp(6), dp(6), dp(6));
            LinearLayout who = new LinearLayout(this);
            who.setOrientation(LinearLayout.VERTICAL);
            TextView name = text(15, PLAYER_COLORS[p]);
            name.setTypeface(Typeface.DEFAULT_BOLD);
            name.setText("Player " + (p + 1));
            who.addView(name);
            String ownerName = seats != null ? seats.optString(p, "") : "";
            TextView owner = text(12, 0xffaaaaaa);
            owner.setText(p == seat ? "you" : p == 0 ? "VR player"
                    : ownerName.isEmpty() ? "free" : ownerName);
            who.addView(owner);
            row.addView(who, new LinearLayout.LayoutParams(dp(110), ViewGroup.LayoutParams.WRAP_CONTENT));
            boolean yours = p == seat;
            if (!yours) {
                // Somebody else's place (or the VR player's): only they change it.
                TextView taken = text(14, 0xffcccccc);
                taken.setText(holder != null ? holder.optString("name")
                        : p == 0 || !ownerName.isEmpty() ? "no controller" : "nobody");
                taken.setPadding(dp(10), dp(8), dp(10), dp(8));
                row.addView(taken, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1));
                if (p >= 1 && ownerName.isEmpty()) {
                    Button move = button("Play as P" + (p + 1), 0xff2c3e66, v -> moveTo(player));
                    move.setTag("move#" + p);
                    if (move.getTag().equals(focusedTag)) {
                        refocus = move;
                    }
                    row.addView(move);
                }
            } else {
                List<String> keys = new ArrayList<>();
                List<String> entries = new ArrayList<>();
                keys.add("");
                entries.add("No controller");
                if (holder != null) {
                    keys.add(holder.optString("key"));
                    entries.add(label(holder));
                }
                for (JSONObject c : free) {
                    keys.add(c.optString("key"));
                    entries.add(label(c));
                }
                final String current = holder != null ? holder.optString("key") : "";
                Spinner choice = choice(entries.toArray(new String[0]), holder != null ? 1 : 0,
                        PLAYER_COLORS[p], position -> {
                            if (position > 0) {
                                assign(keys.get(position), player);
                            } else if (!current.isEmpty()) {
                                assign(current, -1);
                            }
                        });
                choice.setTag("player#" + p);
                if (choice.getTag().equals(focusedTag)) {
                    refocus = choice;
                }
                row.addView(choice, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1));
            }
            if (yours) {
                GradientDrawable mark = new GradientDrawable();
                mark.setColor(0x18ffffff);
                mark.setCornerRadius(dp(10));
                row.setBackground(mark);
                TextView tag = text(12, Color.WHITE);
                tag.setText(" You ");
                GradientDrawable tagShape = new GradientDrawable();
                tagShape.setColor(PLAYER_COLORS[p]);
                tagShape.setCornerRadius(dp(8));
                tag.setBackground(tagShape);
                tag.setPadding(dp(6), dp(2), dp(6), dp(2));
                LinearLayout.LayoutParams tagParams = new LinearLayout.LayoutParams(
                        ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
                tagParams.setMargins(dp(8), 0, 0, 0);
                row.addView(tag, tagParams);
            }
            playersList.addView(row);
        }
        TextView note = text(13, 0xffaaaaaa);
        StringBuilder freeNames = new StringBuilder();
        for (JSONObject c : free) {
            freeNames.append(freeNames.length() == 0 ? "" : ", ").append(label(c));
        }
        note.setText(free.isEmpty() ? "No free controllers: pair a gamepad to this device or to the Quest."
                : "Free controllers you can pick: " + freeNames);
        note.setPadding(0, dp(8), 0, 0);
        playersList.addView(note);
        if (refocus != null) {
            refocus.requestFocus();
        } else if (focused != null) {
            View first = firstButton(playersList);
            if (first != null) {
                first.requestFocus();
            }
        }
    }

    interface Chosen {
        void on(int position);
    }

    /** A dropdown that calls `chosen` only when the person picks another entry. */
    private Spinner choice(String[] entries, int selected, int fill, Chosen chosen) {
        Spinner spinner = new Spinner(this, Spinner.MODE_DROPDOWN);
        ArrayAdapter<String> adapter = new ArrayAdapter<String>(this,
                android.R.layout.simple_spinner_item, entries) {
            @Override
            public View getView(int position, View convert, ViewGroup parent) {
                TextView view = (TextView) super.getView(position, convert, parent);
                view.setTextColor(Color.WHITE);
                view.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15);
                return view;
            }

            @Override
            public View getDropDownView(int position, View convert, ViewGroup parent) {
                TextView view = (TextView) super.getDropDownView(position, convert, parent);
                view.setTextColor(Color.WHITE);
                view.setBackgroundColor(0xff1a1a1a);
                view.setPadding(dp(14), dp(12), dp(14), dp(12));
                return view;
            }
        };
        adapter.setDropDownViewResource(android.R.layout.simple_spinner_dropdown_item);
        spinner.setAdapter(adapter);
        spinner.setBackground(buttonBackground(fill));
        spinner.setPadding(dp(10), dp(4), dp(10), dp(4));
        spinner.setPopupBackgroundDrawable(new android.graphics.drawable.ColorDrawable(0xff1a1a1a));
        spinner.setSelection(selected, false);
        spinner.setFocusable(true);
        spinner.setOnItemSelectedListener(new AdapterView.OnItemSelectedListener() {
            @Override
            public void onItemSelected(AdapterView<?> parent, View view, int position, long id) {
                if (position != selected) {
                    chosen.on(position);
                }
            }

            @Override
            public void onNothingSelected(AdapterView<?> parent) {}
        });
        return spinner;
    }

    private void assign(String key, int player) {
        WsClient socket = client;
        if (socket == null) {
            return;
        }
        byte[] k = key.getBytes(StandardCharsets.UTF_8);
        byte[] msg = new byte[3 + k.length];
        msg[0] = 0x11;
        msg[1] = (byte) k.length;
        System.arraycopy(k, 0, msg, 2, k.length);
        msg[2 + k.length] = (byte) player;
        net.post(() -> socket.sendBinary(msg));
    }

    // --- gamepads -----------------------------------------------------------------------------

    private static boolean isGamepad(InputDevice device) {
        return device != null && !device.isVirtual()
                && (device.supportsSource(InputDevice.SOURCE_GAMEPAD)
                        || device.supportsSource(InputDevice.SOURCE_JOYSTICK));
    }

    private Pad pad(InputDevice device) {
        synchronized (pads) {
            Pad pad = pads.get(device.getId());
            if (pad == null) {
                pad = new Pad(padId(device), device);
                pads.put(device.getId(), pad);
            }
            return pad;
        }
    }

    /**
     * The same number for a gamepad every time (by its descriptor), so that it keeps the player
     * it was locked to in the headset's list of players.
     */
    private int padId(InputDevice device) {
        SharedPreferences prefs = getSharedPreferences("pads", MODE_PRIVATE);
        String descriptor = device.getDescriptor();
        if (descriptor == null) {
            return 100 + (nextPadId++ & 0x1f);
        }
        int id = prefs.getInt(descriptor, -1);
        if (id < 0) {
            id = prefs.getInt("next", 0) & 0x7f;
            prefs.edit().putInt(descriptor, id).putInt("next", id + 1).apply();
        }
        return id;
    }

    /** Who this device is for good, and what it is called, said once per connection. */
    private WsClient introduced;

    private byte[] hello() {
        SharedPreferences prefs = getSharedPreferences("pads", MODE_PRIVATE);
        String id = prefs.getString("device_id", null);
        if (id == null) {
            id = java.util.UUID.randomUUID().toString().replace("-", "").substring(0, 16);
            prefs.edit().putString("device_id", id).apply();
        }
        String name = null;
        try {
            name = android.provider.Settings.Global.getString(getContentResolver(), "device_name");
        } catch (RuntimeException e) {
            // Not offered here.
        }
        if (name == null || name.isEmpty()) {
            name = android.os.Build.MODEL;
        }
        byte[] i = id.getBytes(StandardCharsets.US_ASCII);
        byte[] n = name.getBytes(StandardCharsets.UTF_8);
        int length = Math.min(n.length, 60);
        byte[] msg = new byte[3 + i.length + length];
        msg[0] = 0x14;
        msg[1] = (byte) i.length;
        System.arraycopy(i, 0, msg, 2, i.length);
        msg[2 + i.length] = (byte) length;
        System.arraycopy(n, 0, msg, 3 + i.length, length);
        return msg;
    }

    private static int buttonFor(int keyCode) {
        switch (keyCode) {
            case KeyEvent.KEYCODE_BUTTON_A: return CROSS;
            case KeyEvent.KEYCODE_BUTTON_B: return CIRCLE;
            case KeyEvent.KEYCODE_BUTTON_X: return SQUARE;
            case KeyEvent.KEYCODE_BUTTON_Y: return TRIANGLE;
            case KeyEvent.KEYCODE_BUTTON_L1: return L1;
            case KeyEvent.KEYCODE_BUTTON_R1: return R1;
            case KeyEvent.KEYCODE_BUTTON_L2: return L2;
            case KeyEvent.KEYCODE_BUTTON_R2: return R2;
            case KeyEvent.KEYCODE_BUTTON_THUMBL: return L3;
            case KeyEvent.KEYCODE_BUTTON_THUMBR: return R3;
            case KeyEvent.KEYCODE_BUTTON_START: return OPTIONS;
            case KeyEvent.KEYCODE_BUTTON_SELECT:
            case KeyEvent.KEYCODE_BACK: return TOUCHPAD;
            case KeyEvent.KEYCODE_DPAD_UP: return UP;
            case KeyEvent.KEYCODE_DPAD_DOWN: return DOWN;
            case KeyEvent.KEYCODE_DPAD_LEFT: return LEFT;
            case KeyEvent.KEYCODE_DPAD_RIGHT: return RIGHT;
            default: return 0;
        }
    }

    @Override
    public boolean dispatchKeyEvent(KeyEvent event) {
        boolean panel = playersPanel.getVisibility() == View.VISIBLE;
        boolean finding = finderView().getVisibility() == View.VISIBLE;
        int code = event.getKeyCode();
        boolean down = event.getAction() == KeyEvent.ACTION_DOWN && event.getRepeatCount() == 0;
        if (isGamepad(event.getDevice()) && !finding) {
            if (panel) {
                // The list of players is worked with the gamepad: ✕ picks, ○ closes.
                if (code == KeyEvent.KEYCODE_BUTTON_B || code == KeyEvent.KEYCODE_BACK) {
                    if (down) {
                        togglePlayers();
                    }
                    return true;
                }
                if (code == KeyEvent.KEYCODE_BUTTON_A) {
                    if (down && getCurrentFocus() != null) {
                        getCurrentFocus().performClick();
                    }
                    return true;
                }
                return super.dispatchKeyEvent(event);
            }
            int button = buttonFor(code);
            if (button == 0 && code != KeyEvent.KEYCODE_BUTTON_MODE) {
                return super.dispatchKeyEvent(event);
            }
            Pad pad = pad(event.getDevice());
            synchronized (pads) {
                if (event.getAction() == KeyEvent.ACTION_DOWN) {
                    pad.keys |= button;
                } else if (event.getAction() == KeyEvent.ACTION_UP) {
                    pad.keys &= ~button;
                }
                // SHARE and OPTIONS together open the list of players.
                if ((pad.keys & (TOUCHPAD | OPTIONS)) == (TOUCHPAD | OPTIONS) && down) {
                    pad.keys = 0;
                    ui.post(this::togglePlayers);
                }
            }
            return true;
        }
        // A remote (or keyboard): the confirming and menu buttons open the list of players,
        // back closes it, and leaves the picture for the list of headsets.
        if (!finding && down) {
            switch (code) {
                case KeyEvent.KEYCODE_MENU:
                    togglePlayers();
                    return true;
                case KeyEvent.KEYCODE_DPAD_CENTER:
                case KeyEvent.KEYCODE_ENTER:
                    if (!panel) {
                        togglePlayers();
                        return true;
                    }
                    break;
                case KeyEvent.KEYCODE_BACK:
                    if (panel) {
                        togglePlayers();
                    } else {
                        userLeft = true;
                        disconnect();
                        host = null;
                        showFinder("Pick your Quest, or type its address.");
                    }
                    return true;
                default:
                    break;
            }
        }
        return super.dispatchKeyEvent(event);
    }

    private static float axis(MotionEvent event, int axis) {
        InputDevice.MotionRange range = event.getDevice() != null
                ? event.getDevice().getMotionRange(axis, event.getSource()) : null;
        float value = event.getAxisValue(axis);
        return range != null && Math.abs(value) <= range.getFlat() ? 0.0f : value;
    }

    @Override
    public boolean dispatchGenericMotionEvent(MotionEvent event) {
        boolean panel = playersPanel.getVisibility() == View.VISIBLE;
        if (!panel && isGamepad(event.getDevice())
                && event.isFromSource(InputDevice.SOURCE_JOYSTICK)
                && event.getAction() == MotionEvent.ACTION_MOVE
                && finderView().getVisibility() != View.VISIBLE) {
            Pad pad = pad(event.getDevice());
            synchronized (pads) {
                pad.lx = axis(event, MotionEvent.AXIS_X);
                pad.ly = axis(event, MotionEvent.AXIS_Y);
                pad.rx = axis(event, pad.rightXAxis);
                pad.ry = axis(event, pad.rightYAxis);
                pad.l2 = Math.max(event.getAxisValue(MotionEvent.AXIS_LTRIGGER),
                        event.getAxisValue(MotionEvent.AXIS_BRAKE));
                pad.r2 = Math.max(event.getAxisValue(MotionEvent.AXIS_RTRIGGER),
                        event.getAxisValue(MotionEvent.AXIS_GAS));
                float hatX = event.getAxisValue(MotionEvent.AXIS_HAT_X);
                float hatY = event.getAxisValue(MotionEvent.AXIS_HAT_Y);
                pad.hat = (hatX < -0.5f ? LEFT : 0) | (hatX > 0.5f ? RIGHT : 0)
                        | (hatY < -0.5f ? UP : 0) | (hatY > 0.5f ? DOWN : 0);
            }
            return true;
        }
        return super.dispatchGenericMotionEvent(event);
    }

    private static int stick(float value) {
        return Math.max(0, Math.min(255, Math.round((value + 1.0f) * 127.5f)));
    }

    private static int trigger(float value) {
        return Math.max(0, Math.min(255, Math.round(value * 255.0f)));
    }

    /** 60 times a second, on the network thread: what the gamepads of this device do. */
    private void sendPadsLoop() {
        net.postDelayed(this::sendPadsLoop, 16);
        WsClient socket = client;
        if (socket == null || !socket.isOpen()) {
            return;
        }
        if (introduced != socket) {
            introduced = socket;
            socket.sendBinary(hello());
        }
        List<byte[]> names = new ArrayList<>();
        byte[] message;
        synchronized (pads) {
            // Gamepads that are gone (switched off) leave the game.
            pads.keySet().removeIf(id -> {
                InputDevice device = InputDevice.getDevice(id);
                return device == null;
            });
            if (pads.isEmpty()) {
                return;
            }
            message = new byte[2 + pads.size() * 11];
            message[0] = 0x10;
            message[1] = (byte) pads.size();
            int o = 2;
            for (Pad pad : pads.values()) {
                if (!pad.nameSent) {
                    byte[] n = pad.name.getBytes(StandardCharsets.UTF_8);
                    int length = Math.min(n.length, 60);
                    byte[] named = new byte[3 + length];
                    named[0] = 0x12;
                    named[1] = (byte) pad.id;
                    named[2] = (byte) length;
                    System.arraycopy(n, 0, named, 3, length);
                    names.add(named);
                    pad.nameSent = true;
                }
                int buttons = pad.keys | pad.hat | (pad.l2 > 0.12f ? L2 : 0)
                        | (pad.r2 > 0.12f ? R2 : 0);
                message[o] = (byte) pad.id;
                message[o + 1] = (byte) buttons;
                message[o + 2] = (byte) (buttons >> 8);
                message[o + 3] = (byte) (buttons >> 16);
                message[o + 4] = (byte) (buttons >> 24);
                message[o + 5] = (byte) stick(pad.lx);
                message[o + 6] = (byte) stick(pad.ly);
                message[o + 7] = (byte) stick(pad.rx);
                message[o + 8] = (byte) stick(pad.ry);
                boolean analog = pad.l2 > 0 || pad.r2 > 0;
                message[o + 9] = (byte) (analog ? trigger(pad.l2) : (pad.keys & L2) != 0 ? 255 : 0);
                message[o + 10] = (byte) (analog ? trigger(pad.r2) : (pad.keys & R2) != 0 ? 255 : 0);
                o += 11;
            }
        }
        for (byte[] named : names) {
            socket.sendBinary(named);
        }
        socket.sendBinary(message);
    }

    private void tickStats() {
        ui.postDelayed(this::tickStats, 1000);
        int f = frames;
        frames = 0;
        long b = bytes;
        bytes = 0;
        if (client != null && lastPicture > 0) {
            stats.setText(f + " fps · " + (b * 8 / 1000) + " kbit/s");
            if (SystemClock.elapsedRealtime() - lastPicture > 3000) {
                message.setText("The game shows nothing on the TV right now.");
                message.setVisibility(View.VISIBLE);
                lastPicture = 0;
            }
        } else if (client != null && message.getVisibility() == View.VISIBLE
                && message.getText().toString().startsWith("Connecting")) {
            if (client.isOpen()) {
                message.setText("Waiting for the TV picture… Start The PlayRoom VR in the headset.");
            }
        } else {
            stats.setText("");
        }
    }
}

package com.anlikklip.mobile;

import android.net.ConnectivityManager;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.Manifest;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.text.Editable;
import android.text.TextWatcher;
import android.view.View;
import android.widget.Button;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.TextView;
import android.widget.Toast;

import androidx.activity.result.ActivityResultLauncher;
import androidx.activity.result.contract.ActivityResultContracts;
import androidx.appcompat.app.AlertDialog;
import androidx.appcompat.app.AppCompatActivity;
import androidx.appcompat.widget.SwitchCompat;
import androidx.core.content.ContextCompat;
import androidx.recyclerview.widget.LinearLayoutManager;
import androidx.recyclerview.widget.RecyclerView;
import androidx.swiperefreshlayout.widget.SwipeRefreshLayout;

import com.journeyapps.barcodescanner.ScanContract;
import com.journeyapps.barcodescanner.ScanOptions;

import java.util.ArrayList;
import java.util.HashSet;
import java.util.List;
import java.util.Locale;
import java.util.Set;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.lang.ref.WeakReference;
import java.util.HashMap;
import java.util.Map;

public class MainActivity extends AppCompatActivity implements ClipAdapter.Listener {
    private static final String PREFS = "anlikklip_prefs";
    private static final String KEY_HOST = "host";
    private static final String KEY_PORT = "port";
    private static final String KEY_PIN = "pin";
    private static final String KEY_AUTO_DL = "auto_dl";
    private static final String KEY_DOWNLOADED = "downloaded_files";

    // Main thread only. Static so a recreated Activity (rotation) does not download a file twice.
    private static final Map<String, ClipItem> inFlight = new HashMap<>();
    private static WeakReference<MainActivity> current = new WeakReference<>(null);
    private static final long SYNC_MS = 10000;
    private static final long BACKGROUND_SYNC_MS = 30000;

    private boolean inForeground = false;
    private boolean refreshInFlight = false;

    private final ExecutorService netExecutor = Executors.newFixedThreadPool(4);
    private final ExecutorService dlExecutor = Executors.newSingleThreadExecutor();
    private final Handler mainHandler = new Handler(Looper.getMainLooper());

    private View viewStatusDot;
    private TextView txtStatus;
    private TextView txtStatsSummary;
    private TextView txtEmptyState;
    private TextView txtSelectedCount;
    private LinearLayout panelConnect;
    private LinearLayout panelControls;
    private LinearLayout panelMultiSelect;
    private EditText edtIp;
    private EditText edtPort;
    private EditText edtPin;
    private EditText edtSearch;
    private Button btnFilterAll;
    private Button btnFilterFav;
    private SwitchCompat swAutoDownload;
    private SwipeRefreshLayout swipeRefresh;

    private ClipAdapter adapter;
    private final List<ClipItem> allClips = new ArrayList<>();
    private final Set<String> downloadedFiles = new HashSet<>();

    private boolean connected = false;
    private boolean onlyFavorites = false;
    private String currentHost = "";
    private int currentPort = 47820;
    private String currentPin = "";
    private ClipItem pendingDownloadClip = null;

    // Network of the last successful connection in this process. The server cannot be authenticated,
    // so the saved PIN is only sent without a tap while the phone stays on that same network.
    private static Network approvedNetwork;
    private final ConnectivityManager.NetworkCallback networkCallback = new ConnectivityManager.NetworkCallback() {
        @Override
        public void onAvailable(Network network) {
            mainHandler.post(() -> {
                if (connected && !network.equals(approvedNetwork)) onNetworkChanged();
            });
        }
    };

    private final Runnable autoSyncRunnable = new Runnable() {
        @Override
        public void run() {
            if (connected && swAutoDownload.isChecked()) {
                if (!refreshInFlight) refreshClips(true);
                mainHandler.postDelayed(this, inForeground ? SYNC_MS : BACKGROUND_SYNC_MS);
            }
        }
    };

    private final ActivityResultLauncher<ScanOptions> qrLauncher =
            registerForActivityResult(new ScanContract(), result -> {
                if (result.getContents() != null) {
                    handleQrPayload(result.getContents());
                }
            });

    private final ActivityResultLauncher<String> storagePermLauncher =
            registerForActivityResult(new ActivityResultContracts.RequestPermission(), granted -> {
                if (granted && pendingDownloadClip != null) {
                    ClipItem c = pendingDownloadClip;
                    pendingDownloadClip = null;
                    startDownload(c);
                } else if (!granted) {
                    pendingDownloadClip = null;
                    Toast.makeText(this, "Galeriye kaydetmek için depolama izni gerekiyor", Toast.LENGTH_LONG).show();
                }
            });

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        setContentView(R.layout.activity_main);

        viewStatusDot = findViewById(R.id.viewStatusDot);
        txtStatus = findViewById(R.id.txtStatus);
        txtStatsSummary = findViewById(R.id.txtStatsSummary);
        txtEmptyState = findViewById(R.id.txtEmptyState);
        txtSelectedCount = findViewById(R.id.txtSelectedCount);
        panelConnect = findViewById(R.id.panelConnect);
        panelControls = findViewById(R.id.panelControls);
        panelMultiSelect = findViewById(R.id.panelMultiSelect);
        edtIp = findViewById(R.id.edtIp);
        edtPort = findViewById(R.id.edtPort);
        edtPin = findViewById(R.id.edtPin);
        edtSearch = findViewById(R.id.edtSearch);
        btnFilterAll = findViewById(R.id.btnFilterAll);
        btnFilterFav = findViewById(R.id.btnFilterFav);
        swAutoDownload = findViewById(R.id.swAutoDownload);
        swipeRefresh = findViewById(R.id.swipeRefresh);

        RecyclerView recycler = findViewById(R.id.recyclerClips);
        recycler.setLayoutManager(new LinearLayoutManager(this));
        adapter = new ClipAdapter(this);
        recycler.setItemAnimator(null);
        recycler.setAdapter(adapter);
        current = new WeakReference<>(this);

        SharedPreferences sp = getSharedPreferences(PREFS, MODE_PRIVATE);
        edtIp.setText(sp.getString(KEY_HOST, ""));
        edtPort.setText(String.valueOf(sp.getInt(KEY_PORT, 47820)));
        edtPin.setText(sp.getString(KEY_PIN, ""));
        swAutoDownload.setChecked(sp.getBoolean(KEY_AUTO_DL, false));
        downloadedFiles.addAll(sp.getStringSet(KEY_DOWNLOADED, new HashSet<>()));

        findViewById(R.id.btnScanQr).setOnClickListener(v -> launchQrScanner());
        findViewById(R.id.btnToggleConnect).setOnClickListener(v ->
                panelConnect.setVisibility(panelConnect.getVisibility() == View.VISIBLE ? View.GONE : View.VISIBLE));
        findViewById(R.id.btnDiscover).setOnClickListener(v -> discoverOnLan());
        findViewById(R.id.btnConnect).setOnClickListener(v -> connectFromInputs());

        findViewById(R.id.btnSelectAll).setOnClickListener(v -> adapter.selectAll());
        findViewById(R.id.btnCancelSelect).setOnClickListener(v -> adapter.clearSelection());
        findViewById(R.id.btnBatchDownload).setOnClickListener(v -> {
            List<ClipItem> sel = adapter.getSelectedItems();
            if (sel.isEmpty()) return;
            for (ClipItem c : sel) {
                onDownloadClip(c);
            }
            Toast.makeText(this, sel.size() + " klip indirme sırasına eklendi", Toast.LENGTH_SHORT).show();
            adapter.clearSelection();
        });

        btnFilterAll.setOnClickListener(v -> {
            onlyFavorites = false;
            updateFilterButtons();
            applyFilter();
        });
        btnFilterFav.setOnClickListener(v -> {
            onlyFavorites = true;
            updateFilterButtons();
            applyFilter();
        });

        edtSearch.addTextChangedListener(new TextWatcher() {
            @Override public void beforeTextChanged(CharSequence s, int start, int count, int after) {}
            @Override public void onTextChanged(CharSequence s, int start, int before, int count) { applyFilter(); }
            @Override public void afterTextChanged(Editable s) {}
        });

        swAutoDownload.setOnCheckedChangeListener((buttonView, isChecked) -> {
            getSharedPreferences(PREFS, MODE_PRIVATE).edit().putBoolean(KEY_AUTO_DL, isChecked).apply();
            mainHandler.removeCallbacks(autoSyncRunnable);
            if (isChecked && connected) {
                mainHandler.postDelayed(autoSyncRunnable, 2000);
            }
        });

        swipeRefresh.setOnRefreshListener(() -> refreshClips(false));

        ConnectivityManager cm = getSystemService(ConnectivityManager.class);
        cm.registerDefaultNetworkCallback(networkCallback);

        if (!edtIp.getText().toString().trim().isEmpty() && !edtPin.getText().toString().trim().isEmpty()) {
            if (approvedNetwork != null && approvedNetwork.equals(cm.getActiveNetwork())) {
                connectFromInputs();
            } else {
                panelConnect.setVisibility(View.VISIBLE);
                txtStatus.setText("Kayıtlı PC'ye bağlanmak için Bağlan'a basın");
            }
        }
    }

    private void onNetworkChanged() {
        connected = false;
        mainHandler.removeCallbacks(autoSyncRunnable);
        currentPin = "";
        adapter.setConnection("", 0, "");
        allClips.clear();
        applyFilter();
        viewStatusDot.setBackgroundResource(R.drawable.bg_dot_offline);
        panelConnect.setVisibility(View.VISIBLE);
        txtStatus.setText("Ağ değişti. Bağlanmak için Bağlan'a basın");
    }

    // Fills in a new target. The saved PIN belongs to the saved PC, so it is not carried to another one.
    private void setTarget(String host, int port) {
        edtIp.setText(host);
        edtPort.setText(String.valueOf(port));
        SharedPreferences sp = getSharedPreferences(PREFS, MODE_PRIVATE);
        if (edtPin.getText().toString().trim().equals(sp.getString(KEY_PIN, ""))
                && (!host.equals(sp.getString(KEY_HOST, "")) || port != sp.getInt(KEY_PORT, 47820))) {
            edtPin.setText("");
        }
    }

    private void launchQrScanner() {
        ScanOptions opts = new ScanOptions();
        opts.setPrompt("PC'deki Anlık Klip QR kodunu okutun");
        opts.setBeepEnabled(false);
        opts.setOrientationLocked(false);
        qrLauncher.launch(opts);
    }

    private void handleQrPayload(String raw) {
        try {
            Uri uri = Uri.parse(raw.trim());
            String host = uri.getHost();
            int port = uri.getPort() > 0 ? uri.getPort() : 47820;
            String pin = uri.getQueryParameter("pin");
            if ("http".equalsIgnoreCase(uri.getScheme()) && host != null && !host.isEmpty()) {
                setTarget(host, port);
                boolean hasPin = pin != null && !pin.isEmpty();
                if (hasPin) {
                    edtPin.setText(pin);
                }
                // Connect at once only for a local address and the code's own PIN
                if (hasPin && ServerDiscovery.isLocalIpv4(host)) {
                    connectFromInputs();
                } else {
                    panelConnect.setVisibility(View.VISIBLE);
                    txtStatus.setText("Adresi kontrol edin, PIN girip Bağlan'a basın: " + host + ":" + port);
                }
                return;
            }
        } catch (Exception ignored) {
        }
        Toast.makeText(this, "Geçersiz QR kod", Toast.LENGTH_SHORT).show();
    }

    private void discoverOnLan() {
        txtStatus.setText("Ağda Anlık Klip aranıyor...");
        netExecutor.execute(() -> {
            List<ServerDiscovery.DiscoveredPc> pcs = ServerDiscovery.discover(1800);
            mainHandler.post(() -> {
                if (pcs.isEmpty()) {
                    txtStatus.setText(connected ? txtStatus.getText() : getString(R.string.status_disconnected));
                    Toast.makeText(this, "Ağda PC bulunamadı. PC'de 'Telefon Aktarımı' açık mı?", Toast.LENGTH_LONG).show();
                    return;
                }
                if (pcs.size() == 1) {
                    ServerDiscovery.DiscoveredPc pc = pcs.get(0);
                    setTarget(pc.ip, pc.port);
                    txtStatus.setText("Bulundu: " + pc.name + " (PIN girip Bağlan'a basın)");
                } else {
                    String[] labels = new String[pcs.size()];
                    for (int i = 0; i < pcs.size(); i++) labels[i] = pcs.get(i).toString();
                    new AlertDialog.Builder(this)
                            .setTitle("PC Seçin")
                            .setItems(labels, (d, which) -> {
                                ServerDiscovery.DiscoveredPc pc = pcs.get(which);
                                setTarget(pc.ip, pc.port);
                            })
                            .show();
                }
            });
        });
    }

    private void connectFromInputs() {
        String host = edtIp.getText().toString().trim();
        String portStr = edtPort.getText().toString().trim();
        String pin = edtPin.getText().toString().trim();
        if (host.isEmpty() || pin.isEmpty()) {
            Toast.makeText(this, "IP ve PIN girin veya QR kod tarayın", Toast.LENGTH_SHORT).show();
            return;
        }
        int port = 47820;
        try { port = Integer.parseInt(portStr); } catch (Exception ignored) {}

        currentHost = host;
        currentPort = port;
        currentPin = pin;
        txtStatus.setText("Bağlanılıyor...");
        ConnectivityManager cm = getSystemService(ConnectivityManager.class);
        Network network = cm.getActiveNetwork();
        // Bind only to Wi-Fi/Ethernet: when this phone is the PC's hotspot the active network is mobile data,
        // and a request bound to it could not reach the PC.
        NetworkCapabilities caps = network == null ? null : cm.getNetworkCapabilities(network);
        boolean lan = caps != null && !caps.hasTransport(NetworkCapabilities.TRANSPORT_VPN)
                && (caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)
                || caps.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET));
        ApiClient.network = lan ? network : null;

        netExecutor.execute(() -> {
            try {
                ApiClient.ServerInfo info = ApiClient.fetchInfo(currentHost, currentPort, currentPin);
                getSharedPreferences(PREFS, MODE_PRIVATE).edit()
                        .putString(KEY_HOST, currentHost)
                        .putInt(KEY_PORT, currentPort)
                        .putString(KEY_PIN, currentPin)
                        .apply();
                mainHandler.post(() -> {
                    approvedNetwork = network;
                    connected = true;
                    viewStatusDot.setBackgroundResource(R.drawable.bg_dot_online);
                    adapter.setConnection(currentHost, currentPort, currentPin);
                    txtStatus.setText("Bağlı: " + info.pcName + " (" + info.clipCount + " klip)");
                    panelConnect.setVisibility(View.GONE);
                    panelControls.setVisibility(View.VISIBLE);
                    refreshClips(false);
                    mainHandler.removeCallbacks(autoSyncRunnable);
                    if (swAutoDownload.isChecked()) {
                        mainHandler.postDelayed(autoSyncRunnable, 10000);
                    }
                });
            } catch (Exception e) {
                mainHandler.post(() -> {
                    connected = false;
                    viewStatusDot.setBackgroundResource(R.drawable.bg_dot_offline);
                    txtStatus.setText("Bağlantı hatası: " + e.getMessage());
                    Toast.makeText(this, "Bağlanılamadı: " + e.getMessage(), Toast.LENGTH_LONG).show();
                });
            }
        });
    }

    private void refreshClips(boolean fromAutoSync) {
        if (!connected) {
            swipeRefresh.setRefreshing(false);
            return;
        }
        refreshInFlight = true;
        netExecutor.execute(() -> {
            try {
                List<ClipItem> fetched = ApiClient.fetchClips(currentHost, currentPort, currentPin);
                mainHandler.post(() -> {
                    refreshInFlight = false;
                    for (ClipItem c : fetched) {
                        c.downloaded = downloadedFiles.contains(c.fileName);
                        ClipItem running = inFlight.get(c.fileName);
                        if (running != null) {
                            // Progress callbacks now update the new object.
                            c.downloading = true;
                            c.downloadProgress = running.downloadProgress;
                            inFlight.put(c.fileName, c);
                        }
                    }
                    allClips.clear();
                    allClips.addAll(fetched);
                    applyFilter();
                    swipeRefresh.setRefreshing(false);
                    if (fromAutoSync && swAutoDownload.isChecked()) {
                        for (ClipItem c : allClips) {
                            if (!c.downloaded && !c.downloading) {
                                startDownload(c);
                            }
                        }
                    }
                });
            } catch (Exception e) {
                mainHandler.post(() -> {
                    refreshInFlight = false;
                    swipeRefresh.setRefreshing(false);
                    if (!fromAutoSync) {
                        Toast.makeText(this, "Liste alınamadı: " + e.getMessage(), Toast.LENGTH_SHORT).show();
                    }
                });
            }
        });
    }

    private void applyFilter() {
        String q = edtSearch.getText().toString().trim().toLowerCase(Locale.ROOT);
        List<ClipItem> filtered = new ArrayList<>();
        for (ClipItem c : allClips) {
            if (onlyFavorites && !c.isFavorite) continue;
            if (!q.isEmpty() && !c.fileName.toLowerCase(Locale.ROOT).contains(q)) continue;
            filtered.add(c);
        }
        adapter.setItems(filtered);
        long totalBytes = 0;
        int dlCount = 0;
        for (ClipItem c : filtered) {
            totalBytes += c.sizeBytes;
            if (c.downloaded) dlCount++;
        }
        double totalMb = totalBytes / (1024.0 * 1024.0);
        String sizeStr = totalMb >= 1000.0
                ? String.format(Locale.US, "%.2f GB", totalMb / 1024.0)
                : String.format(Locale.US, "%.1f MB", totalMb);
        txtStatsSummary.setText(filtered.size() + " klip  •  " + sizeStr + "  •  " + dlCount + " indirildi");

        if (!connected) {
            txtEmptyState.setVisibility(View.VISIBLE);
        } else if (filtered.isEmpty()) {
            txtEmptyState.setText("Gösterilecek klip bulunamadı.");
            txtEmptyState.setVisibility(View.VISIBLE);
        } else {
            txtEmptyState.setVisibility(View.GONE);
        }
    }

    private void updateFilterButtons() {
        btnFilterAll.setBackgroundTintList(ContextCompat.getColorStateList(this, onlyFavorites ? R.color.bg_card : R.color.accent_blue));
        btnFilterFav.setBackgroundTintList(ContextCompat.getColorStateList(this, onlyFavorites ? R.color.accent_blue : R.color.bg_card));
    }

    @Override
    public void onPlayClip(ClipItem item) {
        Intent it = new Intent(this, PlayerActivity.class);
        it.putExtra(PlayerActivity.EXTRA_HOST, currentHost);
        it.putExtra(PlayerActivity.EXTRA_PORT, currentPort);
        it.putExtra(PlayerActivity.EXTRA_PIN, currentPin);
        it.putExtra(PlayerActivity.EXTRA_FILE, item.fileName);
        it.putExtra(PlayerActivity.EXTRA_SIZE, item.sizeBytes);
        startActivity(it);
    }

    @Override
    public void onDownloadClip(ClipItem item) {
        if (Build.VERSION.SDK_INT <= Build.VERSION_CODES.P &&
                ContextCompat.checkSelfPermission(this, Manifest.permission.WRITE_EXTERNAL_STORAGE)
                        != PackageManager.PERMISSION_GRANTED) {
            pendingDownloadClip = item;
            storagePermLauncher.launch(Manifest.permission.WRITE_EXTERNAL_STORAGE);
            return;
        }
        startDownload(item);
    }

    @Override
    public void onSelectionChanged(int selectedCount, boolean selectionMode) {
        panelMultiSelect.setVisibility(selectionMode ? View.VISIBLE : View.GONE);
        txtSelectedCount.setText(selectedCount + " klip seçili");
    }

    private void startDownload(ClipItem item) {
        final String name = item.fileName;
        ClipItem running = inFlight.get(name);
        if (running != null) {
            if (running != item) {
                item.downloading = true;
                item.downloadProgress = running.downloadProgress;
                inFlight.put(name, item);
                adapter.notifyClipUpdated(name);
            }
            return;
        }
        item.downloading = true;
        item.downloadProgress = 0;
        inFlight.put(name, item);
        adapter.notifyClipUpdated(name);

        dlExecutor.execute(new DownloadTask(getApplicationContext(), mainHandler,
                currentHost, currentPort, currentPin, item));
    }

    /** Holds no Activity reference; results go to whichever MainActivity is current. */
    private static final class DownloadTask implements Runnable {
        private final Context app;
        private final Handler main;
        private final String host;
        private final int port;
        private final String pin;
        private final ClipItem item;
        final String name;

        DownloadTask(Context app, Handler main, String host, int port, String pin, ClipItem item) {
            this.app = app;
            this.main = main;
            this.host = host;
            this.port = port;
            this.pin = pin;
            this.item = item;
            this.name = item.fileName;
        }

        @Override
        public void run() {
            try {
                ApiClient.downloadClipToGallery(app, host, port, pin, item, pct ->
                        main.post(() -> {
                            ClipItem c = inFlight.get(name);
                            if (c == null) return;
                            c.downloadProgress = pct;
                            MainActivity a = current.get();
                            if (a != null) a.adapter.notifyClipUpdated(name);
                        }));
                main.post(this::onDone);
            } catch (Exception e) {
                main.post(() -> onFailed(e));
            }
        }

        private void onDone() {
            ClipItem c = inFlight.remove(name);
            SharedPreferences sp = app.getSharedPreferences(PREFS, MODE_PRIVATE);
            Set<String> saved = new HashSet<>(sp.getStringSet(KEY_DOWNLOADED, new HashSet<>()));
            saved.add(name);
            sp.edit().putStringSet(KEY_DOWNLOADED, saved).apply();

            MainActivity a = current.get();
            if (a != null) {
                a.downloadedFiles.add(name);
                for (ClipItem x : a.allClips) {
                    if (x.fileName.equals(name)) markDone(x);
                }
            }
            if (c != null) markDone(c);
            if (a != null) a.adapter.notifyClipUpdated(name);
            Toast.makeText(app, name + " galeriye kaydedildi", Toast.LENGTH_SHORT).show();
        }

        private void onFailed(Exception e) {
            ClipItem c = inFlight.remove(name);
            if (c != null) c.downloading = false;
            MainActivity a = current.get();
            if (a != null) a.adapter.notifyClipUpdated(name);
            Toast.makeText(app, "İndirme hatası: " + e.getMessage(), Toast.LENGTH_LONG).show();
        }

        private static void markDone(ClipItem c) {
            c.downloading = false;
            c.downloaded = true;
            c.downloadProgress = 100;
        }
    }

    @Override
    protected void onStart() {
        super.onStart();
        boolean returning = !inForeground;
        inForeground = true;
        if (returning && connected && swAutoDownload.isChecked()) {
            // Catch up at once and go back to the short interval.
            mainHandler.removeCallbacks(autoSyncRunnable);
            mainHandler.post(autoSyncRunnable);
        }
    }

    @Override
    protected void onStop() {
        inForeground = false;
        super.onStop();
    }

    @Override
    protected void onDestroy() {
        super.onDestroy();
        getSystemService(ConnectivityManager.class).unregisterNetworkCallback(networkCallback);
        mainHandler.removeCallbacks(autoSyncRunnable);
        netExecutor.shutdownNow();
        adapter.shutdown();
        // Queued downloads are dropped with the Activity; the running one finishes and stays in inFlight.
        for (Runnable r : dlExecutor.shutdownNow()) {
            if (r instanceof DownloadTask) inFlight.remove(((DownloadTask) r).name);
        }
        if (current.get() == this) current = new WeakReference<>(null);
    }
}
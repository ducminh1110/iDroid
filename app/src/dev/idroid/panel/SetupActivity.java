// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.Manifest;
import android.app.Activity;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.content.res.ColorStateList;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.net.ConnectivityManager;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.provider.Settings;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.ScrollView;
import android.widget.TextView;

import java.util.Locale;

/**
 * The first-run guide: what a user who has only this app needs before iOS starts. This
 * device (can it run iOS at all), its GPU, Android's limits on an app's processes, the
 * firmware (downloaded from Apple's servers, DownloadService) and what the first start is
 * like. MainActivity opens it while Setup.needed says so.
 */
public final class SetupActivity extends Activity {
    private enum Step { WELCOME, DEVICE, GPU, BACKGROUND, FIRMWARE, NOTICE, FIRST_BOOT }

    private Ui ui;
    private int WHITE, GREY, GREEN, BLUE, AMBER, RED, CARD;  // the palette (Ui), under the names the code reads

    private Step step = Step.WELCOME;
    private final Handler main = new Handler(Looper.getMainLooper());
    private TextView stepLabel, title;
    private LinearLayout body;
    private ScrollView scroll;
    private Button back, next;

    /** The GPU's answer, once asked (it takes a few seconds), and the device it was asked for: a watch's can differ. */
    private static Gpu.Probe gpu;
    private static Device gpuFor;
    private static boolean probing;

    // The firmware step's moving parts, updated in place while a download runs.
    private ProgressBar progress;
    private TextView progressText, progressDetail;
    private String firmwareShape;
    /** A device chosen on the welcome step is being made the app's (Kernel.switchTo takes a moment). */
    private boolean switching;

    @Override
    protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        ui = new Ui(this);
        WHITE = ui.textPrimary;
        GREY = ui.textSecondary;
        GREEN = ui.ok;
        BLUE = ui.info;
        AMBER = ui.warn;
        RED = ui.error;
        CARD = ui.card;
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setBackgroundColor(ui.bg);
        int pad = dp(24);
        root.setPadding(pad, dp(32), pad, dp(16));

        stepLabel = text(root, "", 13, GREY);
        title = text(root, "", 28, WHITE);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        title.setPadding(0, dp(4), 0, dp(16));

        scroll = new ScrollView(this);
        body = new LinearLayout(this);
        body.setOrientation(LinearLayout.VERTICAL);
        scroll.addView(body);
        ui.column(body);
        root.addView(scroll, new LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, 0, 1));

        LinearLayout bar = new LinearLayout(this);
        bar.setGravity(Gravity.CENTER_VERTICAL);
        bar.setPadding(0, dp(12), 0, 0);
        back = new Button(this);
        back.setText(R.string.back);
        back.setOnClickListener(v -> {
            java.util.List<Step> steps = steps();
            int at = steps.indexOf(step);
            if (at > 0) go(steps.get(at - 1));
        });
        flat(back);
        bar.addView(back);
        bar.addView(new View(this), new LinearLayout.LayoutParams(0, 1, 1));
        next = new Button(this);
        primary(next);
        bar.addView(next);
        root.addView(bar);
        setContentView(root);

        if (saved != null) step = Step.valueOf(saved.getString("step", Step.WELCOME.name()));
        else if (DownloadService.running()) step = Step.FIRMWARE;
        else if (Kernel.hasFirmware(this) && Setup.phantom(this) == Setup.Phantom.ON) step = Step.BACKGROUND;
        else if (Setup.needsMacGuide(this)) step = Step.FIRST_BOOT;
        UpdateCheck.onLaunch(this);  // a newer release on GitHub: offered in a dialog
    }

    @Override
    protected void onSaveInstanceState(Bundle out) {
        super.onSaveInstanceState(out);
        out.putString("step", step.name());
    }

    @Override
    protected void onResume() {
        super.onResume();
        render();  // what the user did elsewhere (Settings) shows on coming back
        main.post(tick);
    }

    @Override
    protected void onPause() {
        main.removeCallbacks(tick);
        super.onPause();
    }

    private int ticks;
    private Setup.Phantom shownPhantom;

    private final Runnable tick = new Runnable() {
        @Override
        public void run() {
            if (step == Step.FIRMWARE) {
                if (!firmwareShape().equals(firmwareShape)) render();
                else updateProgress();
            } else if (step == Step.BACKGROUND && ++ticks % 2 == 0) {
                // Lifted with ADB while the page is open: it says so without a round trip.
                if (Setup.phantom(SetupActivity.this) != shownPhantom) render();
            }
            main.postDelayed(this, 500);
        }
    };

    private void go(Step s) {
        step = s;
        render();
        scroll.scrollTo(0, 0);
    }

    private void render() {
        body.removeAllViews();
        progress = null;
        java.util.List<Step> steps = steps();
        int n = steps.indexOf(step), of = steps.size() - 1;
        stepLabel.setText(n <= 0 ? "" : getString(R.string.setup_step, n, of));
        stepLabel.setVisibility(n <= 0 ? View.GONE : View.VISIBLE);  // the welcome step has none: no empty line
        back.setVisibility(n <= 0 ? View.INVISIBLE : View.VISIBLE);
        next.setText(R.string.next);
        next.setEnabled(true);
        next.setOnClickListener(v -> {
            java.util.List<Step> now = steps();
            int at = now.indexOf(step);
            if (at >= 0 && at + 1 < now.size()) go(now.get(at + 1));
        });
        switch (step) {
            case WELCOME: welcome(); break;
            case DEVICE: device(); break;
            case GPU: gpu(); break;
            case BACKGROUND: background(); break;
            case FIRMWARE: firmware(); break;
            case NOTICE:
                // The GPU answered, for a device it was asked for after all, that iOS draws
                // with it: with memory fine too there is nothing to say.
                if (!noticeApplies()) { go(Step.FIRST_BOOT); return; }
                notice(); break;
            case FIRST_BOOT: firstBoot(); break;
        }
        next.setAlpha(next.isEnabled() ? 1 : 0.4f);
    }

    // ---- the steps ----

    private void welcome() {
        title.setText(words(getText(R.string.welcome_title)));
        // One line of what this is, the choice, then the small print: the page is the
        // choice's, and fits a phone's screen without scrolling.
        text(body, getText(R.string.welcome_body), 16, WHITE);
        next.setText(R.string.welcome_start);
        // Which device: the one the app is now is marked, and another is a tap away. The
        // words around, the checks and the firmware that follow are the chosen one's.
        TextView choose = text(body, getString(R.string.welcome_choose), 13, GREY);
        choose.setPadding(0, dp(4), 0, 0);
        Device current = Device.current(this);
        for (Device d : Device.listed()) deviceRow(d, d == current);
        // What Start leads to and under whose license (each row says how much it downloads).
        text(body, getText(R.string.welcome_note), 13, GREY);
        // Until the switch is made the app is still the device before: Start waits for it, or
        // the steps that follow would be that one's.
        next.setEnabled(!switching);
    }

    /** One device of the welcome step's choice: its system, then its name and what it costs to have. */
    private void deviceRow(Device d, boolean chosen) {
        LinearLayout row = new LinearLayout(this);
        row.setGravity(Gravity.CENTER_VERTICAL);
        row.setPadding(dp(16), dp(12), dp(16), dp(12));
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(CARD);
        bg.setCornerRadius(dp(12));
        if (chosen) bg.setStroke(dp(2), GREEN);
        row.setBackground(bg);
        LinearLayout words = new LinearLayout(this);
        words.setOrientation(LinearLayout.VERTICAL);
        TextView name = new TextView(this);
        name.setText(d.system + " " + d.version);
        name.setTextColor(WHITE);
        name.setTextSize(TypedValue.COMPLEX_UNIT_SP, 16);
        name.setTypeface(Typeface.DEFAULT_BOLD);
        words.addView(name);
        TextView detail = new TextView(this);
        detail.setText(d.name + " · " + (d.installed(this) ? getString(R.string.welcome_installed)
                : getString(R.string.welcome_download, Setup.bytes(d.downloadTotal()))));
        detail.setTextColor(GREY);
        detail.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
        words.addView(detail);
        row.addView(words, new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1));
        TextView mark = new TextView(this);
        mark.setText(chosen ? "✓" : "");
        mark.setTextColor(GREEN);
        mark.setTextSize(TypedValue.COMPLEX_UNIT_SP, 18);
        mark.setTypeface(Typeface.DEFAULT_BOLD);
        row.addView(mark);
        row.setContentDescription(name.getText() + ", " + detail.getText());
        row.setSelected(chosen);
        if (!chosen && !switching) row.setOnClickListener(v -> choose(d));
        if (switching) row.setAlpha(0.5f);
        body.addView(row, wrap(dp(8)));
    }

    /**
     * Makes the app the device chosen on the welcome step, as Settings does: the guide goes
     * on for it, or, where its firmware is installed already, the app opens as it. Not while
     * a firmware is downloaded or installed: that is the current device's.
     */
    private void choose(Device d) {
        if (DownloadService.running()) {
            android.widget.Toast.makeText(this, R.string.settings_device_busy, android.widget.Toast.LENGTH_LONG).show();
            return;
        }
        if (switching) return;
        switching = true;
        render();  // Start and the rows wait
        final android.content.Context app = getApplicationContext();
        new Thread(() -> {
            Kernel.switchTo(app, d);
            runOnUiThread(() -> {
                switching = false;
                if (isFinishing() || isDestroyed()) return;
                if (!Setup.needed(app)) {  // set up already: the app opens as it
                    startActivity(new Intent(app, MainActivity.class)
                            .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TASK));
                    finish();
                } else {
                    render();
                }
            });
        }, "choose device").start();
    }

    private void device() {
        title.setText(words(getText(R.string.device_title)));
        text(body, getText(R.string.device_body), 16, WHITE);
        boolean ok = true;

        Setup.CpuCheck cpu = Setup.checkCpu();
        String missing = cpu.missingRequired;
        ok &= missing == null;
        if (missing != null) {
            item(R.string.device_cpu, missing.isEmpty() ? getString(R.string.device_cpu_not64)
                    : getString(R.string.device_cpu_bad, missing), RED);
        } else if (cpu.emulated != null) {
            item(R.string.device_cpu, getString(R.string.device_cpu_emulated, cpu.emulated), AMBER);
        } else {
            item(R.string.device_cpu, getString(R.string.device_cpu_ok), GREEN);
        }

        boolean kernel = Setup.kernelOk(cpu.pauth);
        ok &= kernel;
        String release = Setup.kernelRelease();
        String shortRelease = release.split("-")[0];
        String kernelText;
        if (kernel)
            kernelText = getString(R.string.device_kernel_ok, shortRelease);
        else if (Boolean.TRUE.equals(cpu.pauth))
            kernelText = getString(R.string.device_kernel_bad_pac);
        else
            kernelText = getString(R.string.device_kernel_bad, shortRelease,
                    Setup.kernelMinVersion(cpu.pauth));
        item(R.string.device_kernel, kernelText, kernel ? GREEN : RED);

        memory();

        // Enough for a download, or only for an IPSW already on the phone (amber), or neither.
        boolean storage = Setup.storageOk(this), storageLocal = Setup.storageOkLocal(this);
        ok &= storageLocal;
        String free = Setup.bytes(Setup.freeStorage(this));
        item(R.string.device_storage, Kernel.hasFirmware(this) ? getString(R.string.device_storage_installed, free)
                : storage ? getString(R.string.device_storage_ok, free)
                : storageLocal ? getString(R.string.device_storage_local, free, Setup.bytes(Setup.storageNeeded(this)))
                : getString(R.string.device_storage_low, free, Setup.bytes(Setup.storageNeededLocal(this))),
                storage ? GREEN : storageLocal ? AMBER : RED);

        if (!ok) {
            boolean onlySpace = missing == null && kernel;
            if (onlySpace) button(body, getString(R.string.retry), v -> render());
            else text(body, getString(R.string.device_unsupported), 16, RED);
            // A download given up on may be what takes the room: it can go from here, as the
            // firmware's step, which this one keeps the user from, would let it.
            if (onlySpace && !DownloadService.running() && !Kernel.hasFirmware(this)
                    && FirmwareDownload.have(this) > 0)
                button(body, getString(R.string.firmware_cancel), v -> cancelDownload());
        }
        next.setEnabled(ok);
    }

    /** The device's memory as sold: what Android reports, rounded up to the nearest size sold. */
    private int soldMemory() {
        long total = Setup.totalMemory(this);
        for (int gb : new int[] {2, 3, 4, 6, 8, 10, 12, 16, 18, 20, 24})
            if (total <= ((long) gb << 30)) return gb;
        return 32;
    }

    /** Whether memory is at what the guide recommends: 8 GB (6 GB is supported on the iPhone). */
    private boolean memoryOk() {
        int sold = soldMemory();
        return sold >= 8 || (sold == 6 && Device.current(this) == Device.PHONE);
    }

    /** Below the 8 GB the guide recommends. 6 GB is supported on the iPhone: the notice's reason, not the step's. */
    private boolean memoryBelowRecommended() {
        return soldMemory() < 8;
    }

    /** The device step's memory line, the same words on the notice. */
    private String memoryText() {
        int sold = soldMemory();
        String size = sold + " GB";
        boolean phone = Device.current(this) == Device.PHONE;
        if (sold >= 8) return size;
        if (phone && sold == 6) return getString(R.string.device_memory_supported, size);
        return getString(phone && sold == 4 ? R.string.device_memory_experimental : R.string.device_memory_low, size);
    }

    /** Memory is advisory. Android reports less than the capacity sold, so use the same
     * rounded size for the check and its label. Only the iPhone has been tested at 6 GB. */
    private void memory() {
        item(R.string.device_memory, memoryText(), memoryOk() ? GREEN : AMBER);
    }

    /**
     * The steps this device's guide has: the notice before the start only where it has
     * something to say (noticeApplies).
     */
    private java.util.List<Step> steps() {
        java.util.List<Step> steps = new java.util.ArrayList<>(java.util.Arrays.asList(Step.values()));
        if (!noticeApplies()) steps.remove(Step.NOTICE);
        return steps;
    }

    /**
     * Whether the step before iOS starts has something to say: memory below what the guide
     * recommends, or iOS drawing on the CPU. Where the GPU has not answered yet it may have
     * to: the step asks, and goes on at once where there is nothing to say.
     */
    private boolean noticeApplies() {
        if (!Device.current(this).ios()) return false;  // the phone's and the iPad's guide
        Boolean cpu = cpuRendering();
        return memoryBelowRecommended() || cpu == null || cpu;
    }

    /** Whether iOS will draw on the CPU; null while the GPU has not answered for this device. */
    private Boolean cpuRendering() {
        if (gpu == null || gpuFor != Device.current(this)) return null;
        return gpu.cpuRendering();
    }

    /** Asks the GPU for its answer, as the GPU step does, where it has not been asked for this device. */
    private void askGpu() {
        if (gpuFor != Device.current(this) && !probing) gpu = null;
        if (gpu != null || probing) return;
        probing = true;
        final android.content.Context app = getApplicationContext();
        final Device asked = Device.current(this);
        new Thread(() -> {
            Gpu.Probe p = Gpu.probe(app);
            main.post(() -> {
                gpu = p;
                gpuFor = asked;
                probing = false;
                if (!isFinishing()
                        && (step == Step.GPU || step == Step.NOTICE || step == Step.FIRMWARE))
                    render();
            });
        }, "gpu probe").start();
    }

    private void gpu() {
        title.setText(words(getText(R.string.gpu_title)));
        text(body, getString(R.string.gpu_body), 16, WHITE);
        if (!Gpu.supportsHost()) {
            item(R.string.gpu_title, getString(R.string.gpu_old_android), AMBER);
            if (Device.current(this) == Device.PHONE) text(body, getString(R.string.gpu_camera_unavailable), 14, GREY);
            return;
        }
        askGpu();
        if (gpu == null || gpuFor != Device.current(this)) {
            ProgressBar spinner = new ProgressBar(this);
            spinner.setIndeterminateTintList(ColorStateList.valueOf(GREEN));
            body.addView(spinner, wrap(dp(16)));
            text(body, getString(R.string.gpu_checking), 15, GREY);
            next.setEnabled(false);
            return;
        }
        int appsMsg = Device.current(this) == Device.WATCH ? R.string.gpu_apps : R.string.gpu_apps_device;
        int what = gpu == Gpu.Probe.YES ? R.string.gpu_ok
                : gpu == Gpu.Probe.EXPERIMENTAL ? R.string.gpu_experimental
                : gpu == Gpu.Probe.APPS ? appsMsg
                : gpu == Gpu.Probe.SERVICES ? R.string.gpu_services
                : gpu == Gpu.Probe.NO_HOST ? R.string.gpu_no_host : R.string.gpu_refused;
        int color = gpu == Gpu.Probe.YES || gpu == Gpu.Probe.APPS ? GREEN
                : gpu == Gpu.Probe.EXPERIMENTAL ? BLUE : AMBER;
        item(R.string.gpu_title, getString(what), color);
        if (gpu == Gpu.Probe.NO_HOST || gpu == Gpu.Probe.REFUSED) {
            if (Device.current(this) == Device.PHONE) text(body, getString(R.string.gpu_camera_unavailable), 14, GREY);
            String detail = Gpu.probeDetail(this, gpu);
            text(body, detail, 14, GREY);
            Button copy = button(body, getString(R.string.gpu_copy), null);
            copy.setOnClickListener(v -> {
                getSystemService(ClipboardManager.class).setPrimaryClip(
                        ClipData.newPlainText(getString(R.string.gpu_title), detail));
                copy.setText(R.string.phantom_copied);
            });
        }
    }

    private void background() {
        title.setText(words(getText(R.string.background_title)));
        text(body, getString(R.string.background_body), 16, WHITE);

        Setup.Phantom p = Setup.phantom(this);
        shownPhantom = p;
        switch (p) {
            case NONE: item(R.string.phantom_item, getString(R.string.phantom_not_needed), GREEN); break;
            case OFF: item(R.string.phantom_item, getString(R.string.phantom_off), GREEN); break;
            case ADB: item(R.string.phantom_item, getString(R.string.phantom_adb_confirmed), GREEN); break;
            case ON: item(R.string.phantom_item, getString(R.string.phantom_on), RED); break;
        }
        if (p == Setup.Phantom.ON) {
            // Android 14 has a switch for it in Developer options (some 13s too); 12 only ADB.
            if (Build.VERSION.SDK_INT >= 33) {
                if (!Setup.developerOptions(this)) {
                    text(body, getText(R.string.phantom_how_devoptions), 15, WHITE);
                    button(body, getString(R.string.phantom_open_about), v -> open(Settings.ACTION_DEVICE_INFO_SETTINGS));
                } else {
                    text(body, getText(R.string.phantom_how_settings), 15, WHITE);
                    button(body, getString(R.string.phantom_open_devoptions),
                            v -> open(Settings.ACTION_APPLICATION_DEVELOPMENT_SETTINGS));
                }
                text(body, getString(R.string.phantom_how_adb_fallback), 15, GREY);
            } else {
                text(body, getString(R.string.phantom_how_adb), 15, WHITE);
            }
            String maker = Build.MANUFACTURER.toLowerCase(Locale.ROOT);
            if (maker.contains("xiaomi") || maker.contains("redmi") || maker.contains("poco"))
                text(body, getText(R.string.phantom_adb_xiaomi), 15, AMBER);
            code(Setup.PHANTOM_ADB_COMMANDS);
            LinearLayout row = new LinearLayout(this);
            Button copy = button(row, getString(R.string.phantom_copy), null);
            copy.setOnClickListener(v -> {
                getSystemService(ClipboardManager.class).setPrimaryClip(ClipData.newPlainText("adb", Setup.PHANTOM_ADB_COMMANDS));
                copy.setText(R.string.phantom_copied);
            });
            button(row, getString(R.string.phantom_did_adb), v -> {
                Setup.phantomLiftedWithAdb(this);
                render();
            });
            body.addView(row);
            text(body, getString(R.string.phantom_adb_note), 13, GREY);
        }

        boolean battery = Setup.batteryUnrestricted(this);
        item(R.string.battery_item, getString(battery ? R.string.battery_off : R.string.battery_on), battery ? GREEN : AMBER);
        if (!battery)
            button(body, getString(R.string.battery_allow), v -> {
                try {
                    startActivity(new Intent(Settings.ACTION_REQUEST_IGNORE_BATTERY_OPTIMIZATIONS,
                            Uri.parse("package:" + getPackageName())));
                } catch (RuntimeException e) {
                    open(Settings.ACTION_IGNORE_BATTERY_OPTIMIZATION_SETTINGS);
                }
            });
        String vendor = Build.MANUFACTURER.toLowerCase(Locale.ROOT);
        for (String m : new String[] {"xiaomi", "redmi", "huawei", "honor", "oppo", "vivo", "realme", "oneplus", "meizu"})
            if (vendor.contains(m)) {
                text(body, getString(R.string.vendor_hint), 13, GREY);
                break;
            }
        next.setEnabled(p != Setup.Phantom.ON);
    }

    /** What the firmware step looks like, other than its numbers: rebuilt when this changes. */
    private String firmwareShape() {
        FirmwareDownload.Status s = FirmwareDownload.status;
        return Kernel.hasFirmware(this) + "/" + FirmwareDownload.downloaded(this) + "/" + DownloadService.running()
                + "/" + (s.phase == FirmwareDownload.Phase.FAILED) + "/" + DownloadService.installing()
                + "/" + FirmwareInstall.status.phase + "/" + DownloadService.localRunning()
                + "/" + (FirmwareDownload.have(this) == 0);
    }

    /** The install's step, in words (the notification shows it too). */
    static String installStep(android.content.Context c) {
        String step = FirmwareInstall.stepName();
        if (step == null) return c.getString(R.string.install_starting);
        switch (step) {
            case "system": return c.getString(R.string.install_system);
            case "cryptex": return c.getString(R.string.install_cryptex);
            case "cache": return c.getString(R.string.install_cache);
            case "registry": return c.getString(R.string.install_registry);
            default: return c.getString(R.string.install_data);
        }
    }

    private void firmware() {
        title.setText(words(getText(R.string.firmware_title)));
        firmwareShape = firmwareShape();
        if (Kernel.hasFirmware(this)) {
            item(R.string.firmware_title, getString(R.string.firmware_installed), GREEN);
            return;
        }
        next.setEnabled(false);
        String total = Setup.bytes(FirmwareDownload.total(this));
        Device device = Device.current(this);
        text(body, getString(R.string.firmware_body, device.version, device.build, device.name, total, device.system), 16, WHITE);
        if (DownloadService.localRunning()) {
            text(body, getString(R.string.local_install), 15, WHITE);
            progress = ui.progress(body, dp(20));
            progressText = text(body, "", 15, WHITE);
            progressDetail = text(body, "", 14, GREY);
            button(body, getString(R.string.local_cancel), v -> DownloadService.pause(this));
            updateProgress();
            return;
        }
        if (!DownloadService.running() && FirmwareInstall.status.phase == FirmwareInstall.Phase.FAILED)
            text(body, FirmwareInstall.status.error, 15, RED);
        if (!DownloadService.running() && !FirmwareDownload.downloaded(this)
                && FirmwareDownload.have(this) == 0 && Setup.storageOkLocal(this)) {
            button(body, getString(R.string.local_open), v -> {
                Intent pick = new Intent(Intent.ACTION_OPEN_DOCUMENT).setType("*/*").addCategory(Intent.CATEGORY_OPENABLE);
                pick.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
                startActivityForResult(pick, 42);
            });
            text(body, getString(R.string.local_hint), 14, GREY);
        }
        if (FirmwareDownload.downloaded(this)) {
            // Downloaded: made into the root on this device (FirmwareInstall), which takes minutes.
            item(R.string.firmware_title, getString(R.string.firmware_downloaded), GREEN);
            text(body, getString(R.string.install_body), 15, WHITE);
            if (DownloadService.installing() || DownloadService.running()) {
                progress = ui.progress(body, dp(20));
                progressText = text(body, "", 15, WHITE);
                progressDetail = text(body, "", 14, GREY);
                updateProgress();
            } else {
                button(body, getString(R.string.install_start), v -> {
                    DownloadService.start(this);
                    FirmwareInstall.status.phase = FirmwareInstall.Phase.RUNNING;
                    main.postDelayed(this::render, 100);
                });
                button(body, getString(R.string.firmware_delete), v -> {
                    FirmwareDownload.delete(this);
                    render();
                });
            }
            return;
        }
        boolean running = DownloadService.running();
        if (!running && getSystemService(ConnectivityManager.class).isActiveNetworkMetered())
            text(body, getString(R.string.firmware_metered, total), 15, AMBER);

        progress = ui.progress(body, dp(20));
        progressText = text(body, "", 15, WHITE);
        progressDetail = text(body, "", 14, GREY);
        updateProgress();

        if (running) {
            button(body, getString(R.string.firmware_pause), v -> DownloadService.pause(this));
            return;
        }
        boolean started = FirmwareDownload.have(this) > 0;
        if (!Setup.storageOk(this)) {
            text(body, getString(R.string.device_storage_low, Setup.bytes(Setup.freeStorage(this)),
                    Setup.bytes(Setup.storageNeeded(this))), 15, RED);
            button(body, getString(R.string.retry), v -> render());
        } else {
            button(body, getString(started ? R.string.firmware_resume : R.string.firmware_download), v -> {
                if (Build.VERSION.SDK_INT >= 33
                        && checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED)
                    requestPermissions(new String[] {Manifest.permission.POST_NOTIFICATIONS}, 1);
                DownloadService.start(this);
                FirmwareDownload.status.phase = FirmwareDownload.Phase.CONNECTING;
                // The last install's failure is acted on now: do not show it beside the download.
                FirmwareInstall.status.phase = FirmwareInstall.Phase.IDLE;
                main.postDelayed(this::render, 100);
            });
        }
        // Whatever the room: where it is too little, this is what frees it.
        if (started) button(body, getString(R.string.firmware_cancel), v -> cancelDownload());
    }

    /**
     * Gives up a paused or failed download: what has come so far is deleted, once the user says
     * so, and the download starts from nothing next time. Not while it runs: pause it first.
     */
    private void cancelDownload() {
        new android.app.AlertDialog.Builder(this)
                .setTitle(getString(R.string.firmware_cancel))
                .setMessage(getString(R.string.firmware_cancel_detail, Setup.bytes(FirmwareDownload.have(this))))
                .setNegativeButton(android.R.string.cancel, null)
                .setPositiveButton(R.string.firmware_cancel_confirm, (dialog, which) -> {
                    if (!DownloadService.running()) FirmwareDownload.delete(this);
                    render();
                })
                .show();
    }

    @Override
    protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        if (request == 42 && result == RESULT_OK && data != null && data.getData() != null
                && !DownloadService.running() && !Kernel.hasFirmware(this)
                && !FirmwareDownload.downloaded(this) && FirmwareDownload.have(this) == 0
                && Setup.storageOkLocal(this)) {
            DownloadService.startLocal(this, data.getData());
            main.postDelayed(this::render, 100);
        }
    }

    private void updateProgress() {
        if (progress == null) return;
        if (FirmwareDownload.downloaded(this) || DownloadService.localRunning()) {
            FirmwareInstall.Status i = FirmwareInstall.status;
            boolean on = DownloadService.installing();
            int permille = on ? (int) (i.done * 1000 / FirmwareInstall.total()) : 0;
            progress.setProgress(permille);
            progressText.setText(on ? installStep(this) + " · " + permille / 10 + " %" : "");
            progressDetail.setText(on ? FirmwareInstall.progressDetail(this) : "");
            progressDetail.setTextColor(GREY);
            return;
        }
        FirmwareDownload.Status s = FirmwareDownload.status;
        boolean running = DownloadService.running();
        long done = running ? s.done : FirmwareDownload.have(this);
        progress.setProgress((int) (done * 1000 / FirmwareDownload.total(this)));
        progressText.setText(getString(R.string.firmware_progress, Setup.bytes(done), Setup.bytes(FirmwareDownload.total(this))));
        String detail = "";
        int color = GREY;
        switch (s.phase) {
            case CONNECTING: detail = getString(R.string.firmware_connecting); break;
            case DOWNLOADING:
                if (s.speed > 0) detail = getString(R.string.firmware_speed, Setup.bytes((long) s.speed),
                        Setup.duration(this, (long) ((FirmwareDownload.total(this) - done) / s.speed)));
                break;
            case WAITING: detail = getString(R.string.firmware_waiting, s.retryIn); color = AMBER; break;
            case VERIFYING: detail = getString(R.string.firmware_verifying); break;
            case PAUSED: detail = getString(R.string.firmware_paused); break;
            case FAILED:
                detail = getString(R.string.firmware_error, s.noSpace ? getString(R.string.firmware_no_space) : s.error);
                color = RED;
                break;
            default: break;
        }
        progressDetail.setText(detail);
        progressDetail.setTextColor(color);
    }

    /**
     * The step before the start, where this device is below what iDroid recommends: less
     * memory than the guide asks for, or iOS drawing on the CPU. One framed card, its head
     * the warning and its rows what to expect, so that stutter and screens that do not draw
     * right read as this device's behaviour rather than as bugs.
     */
    private void notice() {
        title.setText(words(getText(R.string.notice_title)));
        Boolean cpu = cpuRendering();
        LinearLayout card = ui.card(body, null, AMBER);
        noticeHead(card);
        if (Boolean.TRUE.equals(cpu))
            ui.noteRow(card, getString(R.string.gpu_title), getString(R.string.notice_cpu));
        if (memoryBelowRecommended())
            ui.noteRow(card, getString(R.string.device_memory),
                    getString(R.string.notice_memory, soldMemory() + " GB"));
        ui.footer(card, getText(R.string.notice_expected));
        if (cpu == null) {
            // The GPU step was not gone through (a guide reopened with the firmware installed):
            // asked for here, a moment, then the step says all it has to or goes on.
            askGpu();
            ProgressBar spinner = new ProgressBar(this);
            spinner.setIndeterminateTintList(ColorStateList.valueOf(GREEN));
            body.addView(spinner, wrap(dp(16)));
            text(body, getString(R.string.gpu_checking), 15, GREY);
            next.setEnabled(false);
        }
        next.setText(getString(R.string.notice_continue));
    }

    /**
     * The notice card's head: the mark above what the device is below and what that means,
     * all on the left edge the card's rows share. The badge is round, so it reads as an icon
     * rather than a character in a column of its own.
     */
    private void noticeHead(LinearLayout card) {
        LinearLayout head = new LinearLayout(this);
        head.setOrientation(LinearLayout.VERTICAL);
        head.setPadding(dp(16), dp(16), dp(16), dp(14));
        TextView mark = new TextView(this);
        mark.setText("!");
        mark.setTextColor(AMBER);
        mark.setTextSize(TypedValue.COMPLEX_UNIT_SP, 20);
        mark.setTypeface(Typeface.DEFAULT_BOLD);
        mark.setGravity(Gravity.CENTER);
        GradientDrawable badge = new GradientDrawable();
        badge.setShape(GradientDrawable.OVAL);
        badge.setColor(Color.argb(0x24, Color.red(AMBER), Color.green(AMBER), Color.blue(AMBER)));
        mark.setBackground(badge);
        int size = dp(36);
        head.addView(mark, new LinearLayout.LayoutParams(size, size));
        TextView t = new TextView(this);
        t.setText(words(getText(R.string.notice_banner_title)));
        t.setTextColor(WHITE);
        t.setTextSize(TypedValue.COMPLEX_UNIT_SP, 17);
        t.setTypeface(Typeface.DEFAULT_BOLD);
        t.setPadding(0, dp(10), 0, 0);
        head.addView(t);
        TextView b = new TextView(this);
        b.setText(words(getText(R.string.notice_banner_body)));
        b.setTextColor(GREY);
        b.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
        b.setLineSpacing(0, 1.2f);
        b.setPadding(0, dp(4), 0, 0);
        head.addView(b);
        card.addView(head);
    }

    private void firstBoot() {
        title.setText(words(getText(R.string.first_boot_title)));
        boolean mac = Device.current(this) == Device.MAC;
        text(body, getText(mac ? R.string.first_boot_body_mac : R.string.first_boot_body), 16, WHITE);
        boolean firmware = Kernel.hasFirmware(this);
        if (!firmware) text(body, getString(R.string.first_boot_no_firmware), 15, RED);
        next.setText(words(getText(R.string.first_boot_start)));
        next.setEnabled(firmware);
        next.setOnClickListener(v -> {
            Setup.markDone(this);
            startActivity(new Intent(this, MainActivity.class));
            finish();
        });
    }

    // ---- views ----

    private void open(String action) {
        try {
            startActivity(new Intent(action));
        } catch (RuntimeException e) {
            startActivity(new Intent(Settings.ACTION_SETTINGS));
        }
    }

    private int dp(float v) {
        return ui.dp(v);
    }

    private LinearLayout.LayoutParams wrap(int top) {
        return ui.wrap(top);
    }

    /** The guide's words, for the device the app is now (Device.words). */
    private CharSequence words(CharSequence s) {
        return ui.words(s);
    }

    private TextView text(LinearLayout parent, CharSequence s, float sp, int color) {
        TextView t = ui.text(parent, s, sp, color, parent == body ? dp(12) : 0);
        return t;
    }

    /** A line of the checks: a mark in the colour of the verdict, what was checked, the finding. */
    private void item(int label, String finding, int color) {
        ui.check(body, getText(label), finding, color);
    }

    private void code(String s) {
        ui.code(body, s);
    }

    private Button button(LinearLayout parent, String label, View.OnClickListener click) {
        return ui.button(parent, label, click);
    }

    private void primary(Button b) {
        ui.primary(b);
    }

    private void flat(Button b) {
        ui.flat(b);
    }
}

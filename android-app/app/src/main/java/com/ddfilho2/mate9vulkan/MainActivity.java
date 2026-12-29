package com.ddfilho2.mate9vulkan;

import android.app.Activity;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Intent;
import android.os.Build;
import android.os.Bundle;
import android.os.Process;
import android.view.View;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileReader;
import java.io.InputStreamReader;
import java.io.RandomAccessFile;
import java.util.Date;
import java.util.Locale;

public final class MainActivity extends Activity {
    private TextView reportView;
    private String report = "";

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);

        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        int pad = dp(14);
        root.setPadding(pad, pad, pad, pad);

        TextView title = new TextView(this);
        title.setText("Mate 9 Vulkan Diagnostics");
        title.setTextSize(21);
        root.addView(title);

        TextView warning = new TextView(this);
        warning.setText("Diagnóstico local. Nenhuma permissão especial é solicitada. O teste Kbase apenas abre e fecha o dispositivo, sem ler, gravar ou enviar ioctls.");
        warning.setTextSize(13);
        warning.setPadding(0, dp(8), 0, dp(8));
        root.addView(warning);

        addButton(root, "Atualizar informações", v -> refresh());
        addButton(root, "Testar abertura do Kbase", v -> testKbase());
        addButton(root, "Copiar relatório", v -> copyReport());
        addButton(root, "Compartilhar relatório", v -> shareReport());

        ScrollView scroll = new ScrollView(this);
        reportView = new TextView(this);
        reportView.setTextSize(12);
        reportView.setTextIsSelectable(true);
        reportView.setTypeface(android.graphics.Typeface.MONOSPACE);
        reportView.setPadding(0, dp(8), 0, dp(16));
        scroll.addView(reportView);
        root.addView(scroll, new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, 0, 1f));

        setContentView(root);
        refresh();
    }

    private int dp(int value) {
        return (int) (value * getResources().getDisplayMetrics().density + 0.5f);
    }

    private void addButton(LinearLayout root, String label, View.OnClickListener listener) {
        Button button = new Button(this);
        button.setText(label);
        button.setOnClickListener(listener);
        root.addView(button);
    }

    private void refresh() {
        StringBuilder out = new StringBuilder();
        out.append("Mate 9 Vulkan Engine - diagnóstico no UID do aplicativo\n");
        out.append("Data: ").append(new Date()).append('\n');
        out.append("App UID: ").append(Process.myUid()).append('\n');
        out.append("App PID: ").append(Process.myPid()).append('\n');
        out.append("Pacote: ").append(getPackageName()).append('\n');
        out.append("Sem root; nenhuma permissão Android especial.\n");

        section(out, "ANDROID / BUILD");
        line(out, "Manufacturer", Build.MANUFACTURER);
        line(out, "Brand", Build.BRAND);
        line(out, "Model", Build.MODEL);
        line(out, "Device", Build.DEVICE);
        line(out, "Product", Build.PRODUCT);
        line(out, "Board", Build.BOARD);
        line(out, "Hardware", Build.HARDWARE);
        line(out, "Android", Build.VERSION.RELEASE);
        line(out, "SDK", String.valueOf(Build.VERSION.SDK_INT));
        line(out, "Security patch", Build.VERSION.SECURITY_PATCH);
        line(out, "Build ID", Build.ID);
        line(out, "Fingerprint", Build.FINGERPRINT);
        line(out, "Supported ABIs", join(Build.SUPPORTED_ABIS));
        line(out, "Kernel", System.getProperty("os.version"));
        line(out, "CPU count", String.valueOf(Runtime.getRuntime().availableProcessors()));

        section(out, "SELECTED SYSTEM PROPERTIES");
        String[] props = {
                "ro.board.platform", "ro.hardware", "ro.product.cpu.abi",
                "ro.product.cpu.abilist", "ro.opengles.version"
        };
        for (String key : props) line(out, key, getprop(key));

        section(out, "CPU DETAILS (FILTERED)");
        appendFiltered(out, "/proc/cpuinfo", new String[] {
                "processor", "Processor", "model name", "BogoMIPS", "Features",
                "CPU architecture", "CPU implementer", "CPU variant", "CPU part", "CPU revision"
        }, 64);

        section(out, "KERNEL VERSION");
        appendLines(out, "/proc/version", 2);

        section(out, "MEMORY SUMMARY");
        appendLines(out, "/proc/meminfo", 16);

        section(out, "KBASE MODULE");
        appendMatches(out, "/proc/modules", new String[] {"mali", "kbase", "ump"}, 30);
        appendLines(out, "/sys/module/mali_kbase/version", 4);
        appendLines(out, "/sys/module/mali/version", 4);

        section(out, "KBASE DEVICE NODE - APP UID");
        File node = new File("/dev/mali0");
        line(out, "Path", node.getAbsolutePath());
        line(out, "Exists", String.valueOf(node.exists()));
        line(out, "Can read metadata", String.valueOf(node.canRead()));
        line(out, "Can write metadata", String.valueOf(node.canWrite()));
        out.append("Metadata flags are not a replacement for the explicit open test.\n");

        section(out, "GRAPHICS FEATURES FROM ANDROID");
        try {
            android.content.pm.FeatureInfo[] features =
                    getPackageManager().getSystemAvailableFeatures();
            int found = 0;
            for (android.content.pm.FeatureInfo feature : features) {
                if (feature.name == null) continue;
                String lower = feature.name.toLowerCase(Locale.ROOT);
                if (lower.contains("vulkan") || lower.contains("opengles")
                        || lower.contains("graphics")) {
                    out.append(feature.name).append(" version=")
                            .append(feature.version).append('\n');
                    found++;
                }
            }
            if (found == 0) out.append("No Vulkan/OpenGL feature names returned.\n");
        } catch (Throwable error) {
            out.append("Feature query error: ").append(describe(error)).append('\n');
        }

        section(out, "SYSTEM GPU LIBRARIES");
        listMatches(out, "/vendor/lib64/egl", new String[] {"mali", "vulkan"});
        listMatches(out, "/vendor/lib64/hw", new String[] {"mali", "vulkan"});
        listMatches(out, "/system/lib64/hw", new String[] {"mali", "vulkan"});
        listMatches(out, "/vendor/lib/egl", new String[] {"mali", "vulkan"});
        listMatches(out, "/vendor/lib/hw", new String[] {"mali", "vulkan"});

        section(out, "SELINUX PROCESS CONTEXT");
        appendLines(out, "/proc/self/attr/current", 1);

        section(out, "LIMITATIONS");
        out.append("- This app runs as its own UID; ADB-shell permissions are different.\n");
        out.append("- Kbase open does not query UAPI and does not prove PanVK compatibility.\n");
        out.append("- No custom Vulkan ICD is loaded and no rendering test is executed.\n");
        out.append("- No root, storage, internet or other runtime permission is requested.\n");

        report = out.toString();
        reportView.setText(report);
    }

    private void testKbase() {
        StringBuilder result = new StringBuilder();
        result.append("\n\n============================================================\n");
        result.append("KBASE OPEN TEST - APP UID ").append(Process.myUid()).append('\n');
        result.append("Open and close only. No read, write or ioctl.\n");

        File node = new File("/dev/mali0");
        if (!node.exists()) {
            result.append("RESULT: /dev/mali0 does not exist.\n");
        } else {
            try (FileInputStream ignored = new FileInputStream(node)) {
                result.append("O_RDONLY: OPEN_OK\n");
            } catch (Throwable error) {
                result.append("O_RDONLY: OPEN_FAILED: ").append(describe(error)).append('\n');
            }

            try (RandomAccessFile ignored = new RandomAccessFile(node, "rw")) {
                result.append("O_RDWR: OPEN_OK (no data written)\n");
            } catch (Throwable error) {
                result.append("O_RDWR: OPEN_FAILED: ").append(describe(error)).append('\n');
            }
        }

        result.append("END KBASE OPEN TEST\n");
        report += result.toString();
        reportView.setText(report);
    }

    private void copyReport() {
        ClipboardManager clipboard =
                (ClipboardManager) getSystemService(CLIPBOARD_SERVICE);
        if (clipboard != null) {
            clipboard.setPrimaryClip(ClipData.newPlainText("Mate 9 diagnostics", report));
            Toast.makeText(this, "Relatório copiado.", Toast.LENGTH_SHORT).show();
        }
    }

    private void shareReport() {
        Intent intent = new Intent(Intent.ACTION_SEND);
        intent.setType("text/plain");
        intent.putExtra(Intent.EXTRA_SUBJECT, "Mate 9 Vulkan Diagnostics");
        intent.putExtra(Intent.EXTRA_TEXT, report);
        startActivity(Intent.createChooser(intent, "Compartilhar diagnóstico"));
    }

    private String getprop(String key) {
        java.lang.Process process = null;
        try {
            process = new ProcessBuilder("/system/bin/getprop", key)
                    .redirectErrorStream(true).start();
            StringBuilder value = new StringBuilder();
            try (BufferedReader reader = new BufferedReader(
                    new InputStreamReader(process.getInputStream()))) {
                String line;
                while ((line = reader.readLine()) != null) value.append(line);
            }
            process.waitFor();
            return value.toString();
        } catch (Throwable error) {
            if (process != null) process.destroy();
            return "(unavailable: " + describe(error) + ")";
        }
    }

    private static void section(StringBuilder out, String title) {
        out.append("\n============================================================\n");
        out.append(title).append('\n');
        out.append("------------------------------------------------------------\n");
    }

    private static void line(StringBuilder out, String key, String value) {
        out.append(key).append(": ")
                .append(value == null ? "(unavailable)" : value).append('\n');
    }

    private static String join(String[] values) {
        if (values == null || values.length == 0) return "(unavailable)";
        StringBuilder out = new StringBuilder();
        for (int i = 0; i < values.length; i++) {
            if (i > 0) out.append(", ");
            out.append(values[i]);
        }
        return out.toString();
    }

    private static void appendLines(StringBuilder out, String path, int maxLines) {
        File file = new File(path);
        if (!file.isFile() || !file.canRead()) {
            out.append(path).append(": not readable\n");
            return;
        }
        try (BufferedReader reader = new BufferedReader(new FileReader(file))) {
            String value;
            int count = 0;
            while (count < maxLines && (value = reader.readLine()) != null) {
                out.append(value).append('\n');
                count++;
            }
        } catch (Throwable error) {
            out.append(path).append(": ").append(describe(error)).append('\n');
        }
    }

    private static void appendFiltered(StringBuilder out, String path,
                                       String[] prefixes, int maxLines) {
        File file = new File(path);
        if (!file.isFile() || !file.canRead()) {
            out.append(path).append(": not readable\n");
            return;
        }
        try (BufferedReader reader = new BufferedReader(new FileReader(file))) {
            String value;
            int count = 0;
            while (count < maxLines && (value = reader.readLine()) != null) {
                for (String prefix : prefixes) {
                    if (value.startsWith(prefix)) {
                        out.append(value).append('\n');
                        count++;
                        break;
                    }
                }
            }
        } catch (Throwable error) {
            out.append(path).append(": ").append(describe(error)).append('\n');
        }
    }

    private static void appendMatches(StringBuilder out, String path,
                                      String[] needles, int maxLines) {
        File file = new File(path);
        if (!file.isFile() || !file.canRead()) {
            out.append(path).append(": not readable\n");
            return;
        }
        try (BufferedReader reader = new BufferedReader(new FileReader(file))) {
            String value;
            int count = 0;
            while (count < maxLines && (value = reader.readLine()) != null) {
                String lower = value.toLowerCase(Locale.ROOT);
                for (String needle : needles) {
                    if (lower.contains(needle)) {
                        out.append(value).append('\n');
                        count++;
                        break;
                    }
                }
            }
        } catch (Throwable error) {
            out.append(path).append(": ").append(describe(error)).append('\n');
        }
    }

    private static void listMatches(StringBuilder out, String path, String[] needles) {
        File dir = new File(path);
        File[] files = dir.listFiles();
        if (files == null) {
            out.append(path).append(": unavailable\n");
            return;
        }
        int count = 0;
        for (File file : files) {
            String lower = file.getName().toLowerCase(Locale.ROOT);
            for (String needle : needles) {
                if (lower.contains(needle)) {
                    out.append(file.getAbsolutePath()).append('\n');
                    count++;
                    break;
                }
            }
        }
        if (count == 0) out.append(path).append(": no matching libraries\n");
    }

    private static String describe(Throwable error) {
        String message = error.getMessage();
        return error.getClass().getSimpleName()
                + (message == null ? "" : ": " + message);
    }
}

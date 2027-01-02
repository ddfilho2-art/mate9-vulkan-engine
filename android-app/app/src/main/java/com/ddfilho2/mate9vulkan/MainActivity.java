package com.ddfilho2.mate9vulkan;

import android.app.Activity;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Intent;
import android.os.Build;
import android.net.Uri;
import android.opengl.EGL14;
import android.opengl.EGLConfig;
import android.opengl.EGLContext;
import android.opengl.EGLDisplay;
import android.opengl.EGLSurface;
import android.opengl.GLES20;
import android.os.Bundle;
import android.os.Process;
import android.graphics.PixelFormat;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import java.io.BufferedReader;
import java.io.BufferedInputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.FileReader;
import java.io.IOException;
import java.io.InputStreamReader;
import java.io.RandomAccessFile;
import java.io.OutputStream;
import java.util.Date;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.security.MessageDigest;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;
import java.util.zip.ZipOutputStream;

public final class MainActivity extends Activity {
    private static final int REQUEST_CREATE_REPORT = 701;
    private static final int REQUEST_IMPORT_DRIVER = 702;
    private static native String nativeRunPanvkTests(String driverPath, Surface surface, int presentationFrames);
    private static native String nativeProbeKbase();
    private static native String nativeProbeAhb(String driverPath);
    private static native String nativeProbeAndroidWsi(String driverPath, Surface surface);
    private static native String nativeRunAndroidWsiPresent(String driverPath, Surface surface, int requestedFrames);
    private static native String nativeRunAndroidWsiGraphics(String driverPath, Surface surface, int requestedFrames);
    private static native String nativeRunAndroidWsiTexture(String driverPath, Surface surface, int requestedFrames);
    private static native String nativeRunAndroidWsiTextureReadback(String driverPath, Surface surface, int requestedFrames);
    private static native String nativeRunAndroidWsiBlendReadback(String driverPath, Surface surface, int requestedFrames);
    private static native String nativeRunAndroidWsiDepthReadback(String driverPath, Surface surface, int requestedFrames);

    static {
        System.loadLibrary("mate9vk");
    }
    private TextView reportView;
    private TextView statusView;
    private SurfaceView surfacePreview;
    private volatile boolean surfaceAvailable;
    private volatile int surfaceWidth;
    private volatile int surfaceHeight;
    // nativeRunPanvkTests uses a shared native report buffer; calls must be serialized.
    private boolean nativeTestsRunning;
    private String report = "";

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);

        // The whole diagnostics page scrolls. The TXT action stays pinned outside it.
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);

        ScrollView pageScroll = new ScrollView(this);
        pageScroll.setFillViewport(true);
        pageScroll.setVerticalScrollBarEnabled(true);
        pageScroll.setScrollbarFadingEnabled(false);
        pageScroll.setScrollBarStyle(View.SCROLLBARS_INSIDE_INSET);
        pageScroll.setOverScrollMode(View.OVER_SCROLL_IF_CONTENT_SCROLLS);
        root.addView(pageScroll, new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, 0, 1f));

        LinearLayout pageContent = new LinearLayout(this);
        pageContent.setOrientation(LinearLayout.VERTICAL);
        int pad = dp(14);
        pageContent.setPadding(pad, pad, pad, pad);
        pageScroll.addView(pageContent, new ScrollView.LayoutParams(
                ScrollView.LayoutParams.MATCH_PARENT, ScrollView.LayoutParams.WRAP_CONTENT));

        TextView title = new TextView(this);
        title.setText("Mate 9 Vulkan Diagnostics");
        title.setTextSize(21);
        pageContent.addView(title);

        TextView warning = new TextView(this);
        warning.setText("Diagnóstico local, sem permissões especiais. A consulta Kbase usa somente a negociação JM e a leitura de propriedades oficiais; não submete trabalhos à GPU. Role esta tela para acessar os controles; o botão Gerar pacote de relatórios separados (ZIP) permanece fixo abaixo.");
        warning.setTextSize(13);
        warning.setPadding(0, dp(8), 0, dp(8));
        pageContent.addView(warning);

        statusView = new TextView(this);
        statusView.setText("Status da bateria: aguardando execução.");
        statusView.setTextSize(13);
        statusView.setPadding(0, dp(4), 0, dp(8));
        pageContent.addView(statusView);

        TextView surfaceLabel = new TextView(this);
        surfaceLabel.setText("Prévia Android: imagem PanVK offscreen copiada para a Surface pela CPU. A bateria mede o BufferQueue; não representa VK_KHR_swapchain.");
        surfaceLabel.setTextSize(12);
        surfaceLabel.setPadding(0, dp(4), 0, dp(4));
        pageContent.addView(surfaceLabel);

        surfacePreview = new SurfaceView(this);
        surfacePreview.setKeepScreenOn(true);
        surfacePreview.getHolder().setFormat(PixelFormat.RGBA_8888);
        surfacePreview.getHolder().addCallback(new SurfaceHolder.Callback() {
            @Override
            public void surfaceCreated(SurfaceHolder holder) {
                Surface surface = holder.getSurface();
                surfaceAvailable = surface != null && surface.isValid();
                surfaceWidth = surfacePreview.getWidth();
                surfaceHeight = surfacePreview.getHeight();
                appendReport("\nSurface lifecycle: created; valid=" + surfaceAvailable
                        + "; view=" + surfaceWidth + "x" + surfaceHeight + "\n");
            }

            @Override
            public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
                Surface surface = holder.getSurface();
                surfaceAvailable = surface != null && surface.isValid();
                surfaceWidth = width;
                surfaceHeight = height;
                appendReport("Surface lifecycle: changed; format=" + format
                        + "; size=" + width + "x" + height
                        + "; valid=" + surfaceAvailable + "\n");
            }

            @Override
            public void surfaceDestroyed(SurfaceHolder holder) {
                surfaceAvailable = false;
                surfaceWidth = 0;
                surfaceHeight = 0;
                appendReport("Surface lifecycle: destroyed.\n");
            }
        });
        pageContent.addView(surfacePreview, new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, dp(148)));

        addButton(pageContent, "Atualizar informações", v -> refresh());
        addButton(pageContent, "Importar driver PanVK (.so ou ZIP)", v -> importPanvkDriver());
        addButton(pageContent, "R18: BATERIA INTEGRADA — R17 + blending constante + recriação swapchain", v -> runSelfTests());
        addButton(pageContent, "Teste isolado: apresentação Android (300 frames)", v -> runSurfacePresentationTest());
        addButton(pageContent, "R8: auditar WSI Vulkan Android (Surface / Swapchain)", v -> runAndroidWsiAudit());
        addButton(pageContent, "R10: swapchain Vulkan — apresentar 1 / 10 / 100 / 500 quadros", v -> runAndroidWsiPresentTest());
        addButton(pageContent, "R11: pipeline gráfica Vulkan — desenhar triângulo (1 / 10 / 100 / 500)", v -> runAndroidWsiGraphicsTest());
        addButton(pageContent, "R12: textura Vulkan — upload + sampler + quad (1 / 10 / 100 / 500)", v -> runAndroidWsiTextureTest());
        addButton(pageContent, "R13: GPU readback — validar pixels RGBA + textura (1 / 10 / 100 / 500)", v -> runAndroidWsiTextureReadbackTest());
        addButton(pageContent, "R14: alpha blending — composição RGBA + GPU readback", v -> runAndroidWsiBlendReadbackTest());
        addButton(pageContent, "R15: depth testing — geometria 3D + oclusão + GPU readback", v -> runAndroidWsiDepthReadbackTest());
        addButton(pageContent, "TESTE R7: DMA-BUF próprio — 12 ciclos / 4 tamanhos", v -> runAhbImportProbe());
        addButton(pageContent, "Testar abertura do Kbase", v -> testKbase());
        addButton(pageContent, "Salvar resumo curto (TXT)", v -> saveSummaryReport());
        addButton(pageContent, "Gerar arquivos separados por grupo de teste (ZIP)", v -> saveSplitReportZip());
        addButton(pageContent, "Copiar relatório", v -> copyReport());
        addButton(pageContent, "Compartilhar relatório", v -> shareReport());

        TextView reportLabel = new TextView(this);
        reportLabel.setText("Relatório de diagnóstico");
        reportLabel.setTextSize(14);
        reportLabel.setPadding(0, dp(12), 0, dp(4));
        pageContent.addView(reportLabel);

        ScrollView reportScroll = new ScrollView(this);
        reportScroll.setVerticalScrollBarEnabled(true);
        reportScroll.setScrollbarFadingEnabled(false);
        reportScroll.setScrollBarStyle(View.SCROLLBARS_INSIDE_INSET);
        reportView = new TextView(this);
        reportView.setTextSize(12);
        reportView.setTextIsSelectable(true);
        reportView.setTypeface(android.graphics.Typeface.MONOSPACE);
        reportView.setPadding(0, dp(8), 0, dp(16));
        reportScroll.addView(reportView);
        pageContent.addView(reportScroll, new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, dp(240)));

        Button saveReportButton = new Button(this);
        saveReportButton.setText("GERAR RELATÓRIOS SEPARADOS (ZIP)");
        saveReportButton.setOnClickListener(v -> saveSplitReportZip());
        LinearLayout.LayoutParams saveButtonParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        saveButtonParams.setMargins(dp(12), dp(4), dp(12), dp(8));
        root.addView(saveReportButton, saveButtonParams);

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
                "ro.product.cpu.abilist", "ro.opengles.version",
                "ro.hardware.gralloc", "ro.vendor.gralloc", "ro.hardware.egl",
                "ro.hardware.vulkan", "ro.product.first_api_level"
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

        section(out, "SYSTEM EGL / OPENGL ES RENDERER");
        appendEglRenderer(out);

        section(out, "SYSTEM GPU LIBRARIES");
        listMatches(out, "/vendor/lib64/egl", new String[] {"mali", "vulkan"});
        listMatches(out, "/vendor/lib64/hw", new String[] {"mali", "vulkan"});
        listMatches(out, "/system/lib64/hw", new String[] {"mali", "vulkan"});
        listMatches(out, "/vendor/lib/egl", new String[] {"mali", "vulkan"});
        listMatches(out, "/vendor/lib/hw", new String[] {"mali", "vulkan"});
        section(out, "GRAPHICS ALLOCATION / COMPOSER HAL LIBRARIES");
        listMatches(out, "/vendor/lib64/hw", new String[] {"gralloc", "allocator", "mapper", "composer", "hwcomposer"});
        listMatches(out, "/vendor/lib/hw", new String[] {"gralloc", "allocator", "mapper", "composer", "hwcomposer"});
        listMatches(out, "/vendor/lib64", new String[] {"gralloc", "allocator", "mapper", "composer", "hwcomposer"});
        listMatches(out, "/vendor/lib", new String[] {"gralloc", "allocator", "mapper", "composer", "hwcomposer"});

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



    private File getImportedDriverFile() {
        File directory = new File(getFilesDir(), "drivers");
        return new File(directory, "libvulkan_panfrost.so");
    }

    private void importPanvkDriver() {
        Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        intent.addCategory(Intent.CATEGORY_OPENABLE);
        intent.setType("*/*");
        intent.putExtra(Intent.EXTRA_TITLE, "Selecione o driver PanVK (.so ou ZIP)");
        try {
            startActivityForResult(intent, REQUEST_IMPORT_DRIVER);
        } catch (Throwable error) {
            Toast.makeText(this, "Não foi possível abrir o seletor: " + describe(error),
                    Toast.LENGTH_LONG).show();
        }
    }

    private void importDriverFromUri(Uri uri) {
        File directory = new File(getFilesDir(), "drivers");
        if (!directory.exists() && !directory.mkdirs()) {
            Toast.makeText(this, "Não foi possível criar a pasta privada do driver.",
                    Toast.LENGTH_LONG).show();
            return;
        }

        File destination = getImportedDriverFile();
        File temporary = new File(directory, "libvulkan_panfrost.so.part");
        long copied = 0;
        boolean extractedFromZip = false;
        try (InputStream source = getContentResolver().openInputStream(uri)) {
            if (source == null) throw new IOException("Não foi possível abrir o arquivo selecionado.");
            BufferedInputStream buffered = new BufferedInputStream(source);
            buffered.mark(4);
            int magic0 = buffered.read();
            int magic1 = buffered.read();
            buffered.reset();
            extractedFromZip = magic0 == 0x50 && magic1 == 0x4b;

            try (FileOutputStream output = new FileOutputStream(temporary)) {
                if (extractedFromZip) {
                    boolean found = false;
                    try (ZipInputStream zip = new ZipInputStream(buffered)) {
                        ZipEntry entry;
                        while ((entry = zip.getNextEntry()) != null) {
                            String entryName = entry.getName();
                            int slash = entryName.lastIndexOf('/');
                            String baseName = slash >= 0 ? entryName.substring(slash + 1) : entryName;
                            if (!entry.isDirectory() && "libvulkan_panfrost.so".equals(baseName)) {
                                copied = copyLimited(zip, output);
                                found = true;
                                break;
                            }
                            zip.closeEntry();
                        }
                    }
                    if (!found) {
                        throw new IOException("O ZIP não contém libvulkan_panfrost.so.");
                    }
                } else {
                    copied = copyLimited(buffered, output);
                }
                output.flush();
            }
        } catch (Throwable error) {
            temporary.delete();
            Toast.makeText(this, "Falha ao importar driver: " + describe(error),
                    Toast.LENGTH_LONG).show();
            return;
        }

        try (RandomAccessFile elf = new RandomAccessFile(temporary, "r")) {
            if (elf.length() < 64) throw new IOException("Arquivo muito pequeno para ser uma biblioteca ELF.");
            byte[] header = new byte[20];
            elf.readFully(header);
            boolean validElf64Arm64 = header[0] == 0x7f && header[1] == 'E'
                    && header[2] == 'L' && header[3] == 'F'
                    && header[4] == 2 && header[5] == 1
                    && header[18] == (byte) 0xb7 && header[19] == 0;
            if (!validElf64Arm64) {
                throw new IOException("O arquivo não é ELF64 AArch64 (ARM64). O driver não foi instalado.");
            }
        } catch (Throwable error) {
            temporary.delete();
            Toast.makeText(this, "Driver rejeitado: " + describe(error),
                    Toast.LENGTH_LONG).show();
            return;
        }

        if (destination.exists() && !destination.delete()) {
            temporary.delete();
            Toast.makeText(this, "Não foi possível substituir o driver anterior.",
                    Toast.LENGTH_LONG).show();
            return;
        }
        if (!temporary.renameTo(destination)) {
            temporary.delete();
            Toast.makeText(this, "Não foi possível finalizar a importação do driver.",
                    Toast.LENGTH_LONG).show();
            return;
        }

        // The app targets API 28 intentionally. The imported file stays inside private app storage.
        // Read/execute is required by the dynamic linker; owner write is removed after import.
        boolean permissionsOk = destination.setReadable(true, true)
                && destination.setExecutable(true, true)
                && destination.setWritable(false, false);
        if (!permissionsOk) {
            destination.delete();
            Toast.makeText(this, "Não foi possível preparar as permissões privadas do driver.",
                    Toast.LENGTH_LONG).show();
            return;
        }

        String hash = sha256(destination);
        String entry = "\n\nPANVK DRIVER IMPORT\nSource: " + (extractedFromZip ? "ZIP package" : "ELF file")
                + "\nPath: " + destination.getAbsolutePath()
                + "\nSize: " + destination.length() + " bytes"
                + "\nSHA-256: " + hash
                + "\nELF check: PASS (ELF64 / AArch64)"
                + "\nNota: a importação não carrega nem ativa o driver. Use Executar bateria de testes.\n";
        appendReport(entry);
        Toast.makeText(this, "Driver importado e verificado. Ainda não foi carregado.",
                Toast.LENGTH_LONG).show();
    }

    private static long copyLimited(InputStream input, OutputStream output) throws IOException {
        byte[] buffer = new byte[64 * 1024];
        long copied = 0;
        int count;
        while ((count = input.read(buffer)) != -1) {
            copied += count;
            if (copied > 180L * 1024L * 1024L) {
                throw new IOException("A biblioteca excede o limite de 180 MiB.");
            }
            output.write(buffer, 0, count);
        }
        return copied;
    }

    private static String sha256(File file) {
        try {
            MessageDigest digest = MessageDigest.getInstance("SHA-256");
            try (InputStream input = new FileInputStream(file)) {
                byte[] buffer = new byte[64 * 1024];
                int count;
                while ((count = input.read(buffer)) != -1) digest.update(buffer, 0, count);
            }
            StringBuilder result = new StringBuilder();
            for (byte value : digest.digest()) result.append(String.format(Locale.ROOT, "%02x", value));
            return result.toString();
        } catch (Throwable error) {
            return "unavailable: " + describe(error);
        }
    }

    private void setTestStatus(String status) {
        runOnUiThread(() -> {
            if (statusView != null) statusView.setText("Status da bateria: " + status);
        });
    }

    private void runSelfTests() {
        if (nativeTestsRunning) {
            Toast.makeText(this, "Já existe um teste PanVK em execução.", Toast.LENGTH_LONG).show();
            return;
        }
        Surface candidateSurface = surfacePreview == null ? null : surfacePreview.getHolder().getSurface();
        final Surface batterySurface = surfaceAvailable && candidateSurface != null && candidateSurface.isValid()
                ? candidateSurface : null;
        nativeTestsRunning = true;
        setTestStatus("iniciando consulta Kbase e testes Vulkan...");
        Toast.makeText(this, "Iniciando bateria completa. Mantenha o aplicativo em primeiro plano.",
                Toast.LENGTH_LONG).show();

        new Thread(() -> {
            StringBuilder tests = new StringBuilder();
            tests.append("\n\n============================================================\n");
            tests.append("MATE 9 VULKAN ENGINE - TESTE INDEPENDENTE\n");
            tests.append("============================================================\n");
            tests.append("Timestamp: ").append(new Date()).append('\n');
            tests.append("App UID: ").append(Process.myUid()).append('\n');

            boolean arm64 = false;
            for (String abi : Build.SUPPORTED_ABIS) {
                if ("arm64-v8a".equals(abi)) arm64 = true;
            }
            tests.append(arm64 ? "PASS" : "FAIL")
                    .append(": ABI arm64-v8a: ").append(join(Build.SUPPORTED_ABIS)).append('\n');
            tests.append(Build.VERSION.SDK_INT >= 28 ? "PASS" : "FAIL")
                    .append(": Android API ").append(Build.VERSION.SDK_INT).append('\n');

            File kbase = new File("/dev/mali0");
            tests.append(kbase.exists() ? "PASS" : "BLOCKED")
                    .append(": nó /dev/mali0 ")
                    .append(kbase.exists() ? "existe" : "não encontrado ou oculto pelo sistema")
                    .append('\n');

            if (kbase.exists()) {
                try (FileInputStream ignored = new FileInputStream(kbase)) {
                    tests.append("PASS: Kbase open O_RDONLY pelo UID do APK.\n");
                } catch (Throwable error) {
                    tests.append("FAIL: Kbase open O_RDONLY: ").append(describe(error)).append('\n');
                }
                try (RandomAccessFile ignored = new RandomAccessFile(kbase, "rw")) {
                    tests.append("PASS: Kbase open O_RDWR pelo UID do APK (nenhum dado escrito).\n");
                } catch (Throwable error) {
                    tests.append("FAIL: Kbase open O_RDWR: ").append(describe(error)).append('\n');
                }
            } else {
                tests.append("BLOCKED: teste de abertura Kbase não executado.\n");
            }

            setTestStatus("consultando Kbase JM / GET_GPUPROPS...");
            tests.append("\nCONSULTA OFICIAL KBASE JM / IDENTIFICAÇÃO DE GPU\n");
            boolean kbaseProbeAccepted = false;
            try {
                String kbaseProbeResult = nativeProbeKbase();
                tests.append(kbaseProbeResult);
                kbaseProbeAccepted = kbaseProbeResult.contains("KBASE PROBE RESULT: PASS");
            } catch (Throwable error) {
                tests.append("FAIL: consulta Kbase nativa: ")
                        .append(describe(error)).append('\n');
            }

            File driver = getImportedDriverFile();
            if (driver.isFile()) {
                tests.append("INFO: driver importado; tamanho=").append(driver.length())
                        .append(" bytes; SHA-256=").append(sha256(driver)).append('\n');
                long pssBeforeKb = android.os.Debug.getPss();
                long nativeHeapBeforeBytes = android.os.Debug.getNativeHeapAllocatedSize();
                long stabilityStartNanos = System.nanoTime();
                boolean normalClearCycle1 = false;
                boolean normalClearCycle2 = false;
                boolean coreCycle1Accepted = false;
                boolean coreCycle2Accepted = false;
                boolean normalClearControlAccepted = false;
                boolean r14Accepted = false;
                boolean r15Accepted = false;
                boolean constantBlendAccepted = false;
                boolean swapchainRecreateAccepted = false;
                boolean bufferQueueAccepted = false;
                String execVaCycle1Log = "";
                String execVaCycle2Log = "";
                try {
                    setTestStatus("PanVK compute + renderização offscreen — ciclo 1/2");
                    String firstCycle = nativeRunPanvkTests(driver.getAbsolutePath(), null, 0);
                    tests.append("\n--- PANVK INITIALIZATION CYCLE 1/2 ---\n");
                    tests.append(firstCycle);
                    normalClearCycle1 = firstCycle.contains("PASS: normal-image CmdClearColorImage readback matched RGBA=(255,0,255,255) at 5/5 sample pixels.");
                    execVaCycle1Log = readFileTail(new File(driver.getAbsolutePath() + ".mesa.log"), 512 * 1024);

                    boolean firstCyclePass =
                            firstCycle.contains("PASS: compute command submitted and fence signalled 300/300 times.")
                            && firstCycle.contains("PASS: GPU compute shader wrote the exact expected value.")
                            && firstCycle.contains("PASS: offscreen graphics command submitted and fence signalled 100/100 times.")
                            && firstCycle.contains("PASS: offscreen triangle rendered; center and background pixels matched.")
                            && !firstCycle.contains("VK_ERROR_DEVICE_LOST")
                            && !firstCycle.contains("MEM_FREE(");
                    coreCycle1Accepted = firstCyclePass;

                    if (firstCyclePass) {
                        setTestStatus("PanVK compute + renderização offscreen — ciclo 2/2");
                        String secondCycle = nativeRunPanvkTests(driver.getAbsolutePath(), null, 0);
                        tests.append("\n--- PANVK INITIALIZATION CYCLE 2/2 (REOPEN / CLEANUP) ---\n");
                        tests.append(secondCycle);
                        normalClearCycle2 = secondCycle.contains("PASS: normal-image CmdClearColorImage readback matched RGBA=(255,0,255,255) at 5/5 sample pixels.");
                        execVaCycle2Log = readFileTail(new File(driver.getAbsolutePath() + ".mesa.log"), 512 * 1024);
                        boolean secondCyclePass =
                                secondCycle.contains("PASS: compute command submitted and fence signalled 300/300 times.")
                                && secondCycle.contains("PASS: GPU compute shader wrote the exact expected value.")
                                && secondCycle.contains("PASS: offscreen graphics command submitted and fence signalled 100/100 times.")
                                && secondCycle.contains("PASS: offscreen triangle rendered; center and background pixels matched.")
                                && !secondCycle.contains("VK_ERROR_DEVICE_LOST")
                                && !secondCycle.contains("MEM_FREE(");
                        coreCycle2Accepted = secondCyclePass;
                        tests.append(secondCyclePass ? "PASS" : "FAIL")
                                .append(": second PanVK initialization, compute, graphics and cleanup cycle.\n");
                    } else {
                        tests.append("SKIP: second PanVK initialization not attempted because cycle 1 core compute/offscreen gates did not pass.\n");
                    }
                    int normalClearPasses = (normalClearCycle1 ? 1 : 0) + (normalClearCycle2 ? 1 : 0);
                    tests.append("NORMAL-IMAGE CmdClearColorImage CONTROL: ")
                            .append(normalClearPasses).append("/2 cycles passed.\n");
                    normalClearControlAccepted = normalClearPasses == 2;
                    tests.append("\nR17 EXECUTABLE VA / SAME_VA FALLBACK AUDIT\n");
                    tests.append(summarizeExecVaRegions(execVaCycle1Log, execVaCycle2Log));
                } catch (Throwable error) {
                    tests.append("FAIL: chamada JNI do teste Vulkan: ")
                            .append(describe(error)).append('\n');
                }
                // AHB is independent from compute/offscreen. Run every cycle even
                // after a previous AHB failure to capture recovery/repeatability.
                tests.append("\n\n============================================================\n");
                tests.append("MATE 9 EXTENDED AHB GPU ACCESS BATTERY\n");
                tests.append("============================================================\n");
                int ahbPassed = 0;
                int ahbFailed = 0;
                int ahbBlocked = 0;
                int ahbReusePassed = 0;
                int ahbReuseFailed = 0;
                int ahbReuseBlocked = 0;
                int ownedDmaStressPassed = 0;
                int rawDmaPassed = 0;
                int ahbBlobPassed = 0;
                int ahbBlobFailed = 0;
                int ahbBlobBlocked = 0;
                int ahbBlobGpuWriteStagePass = 0;
                int ahbBlobGpuWriteStageFail = 0;
                int ahbBlobDirectCpuPass = 0;
                int ahbBlobDirectCpuFail = 0;
                int ahbBlobCpuPreflightPass = 0;
                int ahbBlobCpuPreflightFail = 0;
                int ahbBlobGpuReadPass = 0;
                int ahbBlobGpuReadFail = 0;
                int ahbCpuLockPassed = 0;
                int ahbCpuLockFailed = 0;
                final int ahbCycles = 3;
                for (int cycle = 1; cycle <= ahbCycles; cycle++) {
                    setTestStatus("AHardwareBuffer GPU/readback — ciclo " + cycle + "/" + ahbCycles);
                    tests.append("\n--- AHB ALLOCATION / IMPORT / GPU ROUNDTRIP ")
                            .append(cycle).append("/").append(ahbCycles).append(" ---\n");
                    try {
                        String ahbResult = nativeProbeAhb(driver.getAbsolutePath());
                        tests.append(ahbResult);
                        ahbReusePassed += countOccurrences(ahbResult, "AHB SAME-OBJECT REIMPORT RESULT: PASS");
                        ahbReuseFailed += countOccurrences(ahbResult, "AHB SAME-OBJECT REIMPORT RESULT: FAIL");
                        ahbReuseBlocked += countOccurrences(ahbResult, "AHB SAME-OBJECT REIMPORT RESULT: BLOCKED");
                        ownedDmaStressPassed += countOccurrences(ahbResult, "R7 PANVK-OWNED DMA-BUF STRESS SUMMARY: 12/12 passed; 0 failed; 0 blocked.");
                        rawDmaPassed += countOccurrences(ahbResult, "RAW DMA-BUF FD CONTROL RESULT: PASS");
                        ahbBlobPassed += countOccurrences(ahbResult, "AHB BLOB BUFFER CASE RESULT: PASS");
                        ahbBlobFailed += countOccurrences(ahbResult, "AHB BLOB BUFFER CASE RESULT: FAIL");
                        ahbBlobBlocked += countOccurrences(ahbResult, "AHB BLOB BUFFER CASE RESULT: BLOCKED");
                        ahbBlobGpuWriteStagePass += countOccurrences(ahbResult, "AHB BLOB GPU fill -> Vulkan staging: PASS");
                        ahbBlobGpuWriteStageFail += countOccurrences(ahbResult, "AHB BLOB GPU fill -> Vulkan staging: FAIL");
                        ahbBlobDirectCpuPass += countOccurrences(ahbResult, "AHB BLOB GPU WRITE -> AHB CPU READBACK: PASS");
                        ahbBlobDirectCpuFail += countOccurrences(ahbResult, "AHB BLOB GPU WRITE -> AHB CPU READBACK: FAIL");
                        ahbBlobCpuPreflightPass += countOccurrences(ahbResult, "AHB BLOB CPU WRITE -> CPU READ PREFLIGHT: PASS");
                        ahbBlobCpuPreflightFail += countOccurrences(ahbResult, "AHB BLOB CPU WRITE -> CPU READ PREFLIGHT: FAIL");
                        ahbBlobGpuReadPass += countOccurrences(ahbResult, "AHB BLOB CPU WRITE -> GPU COPY -> CPU READBACK: PASS");
                        ahbBlobGpuReadFail += countOccurrences(ahbResult, "AHB BLOB CPU WRITE -> GPU COPY -> CPU READBACK: FAIL");
                        if (ahbResult.contains("AHB GPU WRITE/AHB-CPU READBACK RESULT: PASS")) {
                            ahbCpuLockPassed++;
                        } else if (ahbResult.contains("AHB GPU WRITE/AHB-CPU READBACK RESULT: FAIL")) {
                            ahbCpuLockFailed++;
                        }
                        boolean cyclePass = ahbResult.contains("AHB IMPORT + GPU ACCESS PROBE RESULT: PASS")
                                && ahbResult.contains("AHB GPU WRITE/VULKAN READBACK RESULT: PASS")
                                && ahbResult.contains("AHB GPU WRITE/AHB-CPU READBACK RESULT: PASS")
                                && ahbResult.contains("AHB SAME-OBJECT REIMPORT RESULT: PASS")
                                && ahbResult.contains("AHB BLOB BUFFER BATTERY SUMMARY: 3/3 passed; 0 failed; 0 blocked.")
                                && ahbResult.contains("R7 PANVK-OWNED DMA-BUF STRESS SUMMARY: 12/12 passed; 0 failed; 0 blocked.")
                                && countOccurrences(ahbResult, "RAW DMA-BUF FD CONTROL RESULT: PASS") == 3;                        if (cyclePass) {
                            ahbPassed++;
                            tests.append("PASS: AHB allocation/import/GPU readback cycle ")
                                    .append(cycle).append("/").append(ahbCycles).append(".\n");
                        } else if (ahbResult.contains("BLOCKED:")) {
                            ahbBlocked++;
                            tests.append("BLOCKED: AHB allocation/import/GPU readback cycle ")
                                    .append(cycle).append("/").append(ahbCycles).append(".\n");
                        } else {
                            ahbFailed++;
                            tests.append("FAIL: AHB allocation/import/GPU readback cycle ")
                                    .append(cycle).append("/").append(ahbCycles).append(".\n");
                        }
                    } catch (Throwable error) {
                        ahbFailed++;
                        tests.append("FAIL: AHB cycle ").append(cycle).append(": ")
                                .append(describe(error)).append('\n');
                    }
                }
                tests.append("\nAHB RGBA IMAGE BATTERY SUMMARY: ").append(ahbPassed).append("/")
                        .append(ahbCycles).append(" cycles passed; ")
                        .append(ahbFailed).append(" failed; ")
                        .append(ahbBlocked).append(" blocked.\n");
                tests.append("Each image cycle tests five colors across the full image using an independent Vulkan staging-buffer readback, then compares direct AHardwareBuffer CPU locking.\n");
                tests.append("AHB SAME-OBJECT REIMPORT: ").append(ahbReusePassed)
                        .append(" pass / ").append(ahbReuseFailed).append(" fail / ")
                        .append(ahbReuseBlocked).append(" blocked (target 3 objects x 100 fresh import lifecycles).\n");
                tests.append("PanVK-owned DMA-BUF stress batteries: ").append(ownedDmaStressPassed)
                        .append("/3 passed; raw DMA-BUF FD controls: ").append(rawDmaPassed)
                        .append("/9 passed.\n");
                tests.append("AHB direct CPU-lock readback: ").append(ahbCpuLockPassed).append("/")
                        .append(ahbCycles).append(" cycles passed; ").append(ahbCpuLockFailed)
                        .append(" failed. This is independent from Vulkan staging readback.\n");
                tests.append("VALID AHB BLOB / GPU_DATA_BUFFER BATTERY: ").append(ahbBlobPassed)
                        .append(" passed; ").append(ahbBlobFailed).append(" failed; ")
                        .append(ahbBlobBlocked).append(" blocked across ").append(ahbCycles * 3)
                        .append(" independent test cases / ").append(ahbCycles * 6)
                        .append(" AHardwareBuffer allocations (64 KiB, 256 KiB, 1 MiB per cycle; separate GPU-write and GPU-read buffers).\n");
                tests.append("BLOB GPU write -> Vulkan staging: ").append(ahbBlobGpuWriteStagePass)
                        .append(" pass / ").append(ahbBlobGpuWriteStageFail).append(" fail.\n");
                tests.append("BLOB GPU write -> direct AHB CPU mapping: ").append(ahbBlobDirectCpuPass)
                        .append(" pass / ").append(ahbBlobDirectCpuFail).append(" fail.\n");
                tests.append("BLOB CPU pattern preflight readback: ").append(ahbBlobCpuPreflightPass)
                        .append(" pass / ").append(ahbBlobCpuPreflightFail).append(" fail.\n");
                tests.append("BLOB CPU write -> GPU copy -> Vulkan staging: ").append(ahbBlobGpuReadPass)
                        .append(" pass / ").append(ahbBlobGpuReadFail).append(" fail.\n");
                tests.append("BLOB tests use VK_ANDROID_external_memory_android_hardware_buffer; raw DMA-BUF import of an RGBA image as VkBuffer is no longer used.\n");
                long stabilityElapsedMs = (System.nanoTime() - stabilityStartNanos) / 1000000L;
                long pssAfterKb = android.os.Debug.getPss();
                long nativeHeapAfterBytes = android.os.Debug.getNativeHeapAllocatedSize();
                tests.append("Stability suite elapsed: ").append(stabilityElapsedMs).append(" ms\n");
                tests.append("Process PSS before/after: ").append(pssBeforeKb).append("/")
                        .append(pssAfterKb).append(" kB (delta ")
                        .append(pssAfterKb - pssBeforeKb).append(" kB)\n");
                tests.append("Native heap before/after: ").append(nativeHeapBeforeBytes).append("/")
                        .append(nativeHeapAfterBytes).append(" bytes (delta ")
                        .append(nativeHeapAfterBytes - nativeHeapBeforeBytes).append(" bytes)\n");
                tests.append("Memory deltas are informational; no pass/fail threshold is inferred from one sample.\n");
                if (batterySurface != null && batterySurface.isValid()) {
                    setTestStatus("Surface Android — 300 buffers CPU-copy");
                    tests.append("\n\n============================================================\n");
                    tests.append("ANDROID SURFACE / BUFFERQUEUE STRESS (300 FRAMES)\n");
                    tests.append("============================================================\n");
                    try {
                        String surfaceResult = nativeRunPanvkTests(driver.getAbsolutePath(), batterySurface, 300);
                        tests.append(surfaceResult);
                        boolean surfacePass = surfaceResult.contains("Surface CPU-copy presentation: 300/300 buffers posted.")
                                && surfaceResult.contains("PASS: all 300 GPU-rendered readback frames were posted to Android Surface.")
                                && !surfaceResult.contains("FAIL: Android Surface presentation stopped");
                        bufferQueueAccepted = surfacePass;
                        tests.append(surfacePass ? "PASS" : "FAIL")
                                .append(": Android Surface/BufferQueue 300-frame stress.\n");
                    } catch (Throwable error) {
                        tests.append("FAIL: Android Surface stress: ").append(describe(error)).append('\n');
                    }
                } else {
                    tests.append("\nANDROID SURFACE / BUFFERQUEUE STRESS: BLOCKED (SurfaceView unavailable when battery started).\n");
                }

                if (batterySurface != null && batterySurface.isValid()) {
                    setTestStatus("R8 Android WSI — auditoria de extensões e superfície");
                    tests.append("\n\n============================================================\n");
                    tests.append("R8 ANDROID VULKAN WSI CAPABILITY AUDIT\n");
                    tests.append("============================================================\n");
                    try {
                        tests.append(nativeProbeAndroidWsi(driver.getAbsolutePath(), batterySurface));
                    } catch (Throwable error) {
                        tests.append("FAIL: R8 Android WSI audit JNI: ")
                                .append(describe(error)).append('\n');
                    }
                } else {
                    tests.append("\nR8 ANDROID WSI CAPABILITY AUDIT: BLOCKED (SurfaceView unavailable).\n");
                }

            // R16: execute alpha and depth graphics regressions in the same integrated run.
            if (batterySurface != null && batterySurface.isValid()) {
                setTestStatus("R16 alpha blending — 500 apresentações + readback");
                tests.append("\n\n============================================================\n");
                tests.append("R16 GRAPHICS REGRESSION — R14 ALPHA BLENDING\n");
                tests.append("============================================================\n");
                try {
                    String blend = nativeRunAndroidWsiBlendReadback(driver.getAbsolutePath(), batterySurface, 500);
                    tests.append(blend);
                    boolean constantBlendPass = blend.contains("R18 CONSTANT BLEND ACCEPTANCE: PASS");
                    constantBlendAccepted = constantBlendPass;
                    boolean blendPass = blend.contains("R14 PIXEL VALIDATION: pass=8 fail=0 total=8")
                            && blend.contains("presentCalls=500")
                            && blend.contains("presentSuccess=500")
                            && blend.contains("presentFailures=0")
                            && blend.contains("completedFrames=500")
                            && constantBlendPass;
                    r14Accepted = blendPass;
                    tests.append(blendPass ? "PASS" : "FAIL")
                            .append(": R18 alpha + constant-color blending and 500-frame presentation.\n");
                } catch (Throwable error) {
                    tests.append("FAIL: R16 alpha-blending regression: ").append(describe(error)).append('\n');
                }

                setTestStatus("R16 depth testing — 500 apresentações + readback");
                tests.append("\n\n============================================================\n");
                tests.append("R16 GRAPHICS REGRESSION — R15 DEPTH TESTING\n");
                tests.append("============================================================\n");
                try {
                    String depth = nativeRunAndroidWsiDepthReadback(driver.getAbsolutePath(), batterySurface, 500);
                    tests.append(depth);
                    swapchainRecreateAccepted = depth.contains("R18 SWAPCHAIN RECREATE: PASS");
                    boolean depthPass = depth.contains("R15 DEPTH PIXEL VALIDATION: pass=3 fail=0 total=3")
                            && depth.contains("presentCalls=500")
                            && depth.contains("presentSuccess=500")
                            && depth.contains("presentFailures=0")
                            && depth.contains("completedFrames=500")
                            && swapchainRecreateAccepted;
                    r15Accepted = depthPass;
                    tests.append(depthPass ? "PASS" : "FAIL")
                            .append(": R18 oldSwapchain replacement + depth-testing regression and 500-frame presentation.\n");
                } catch (Throwable error) {
                    tests.append("FAIL: R16 depth-testing regression: ").append(describe(error)).append('\n');
                }
            } else {
                tests.append("\nR16 GRAPHICS REGRESSION: BLOCKED (SurfaceView unavailable).\n");
            }

            String execVaSummary = summarizeExecVaRegions(execVaCycle1Log, execVaCycle2Log);
            boolean execVaAccepted = execVaSummary.contains("EXEC_VA REGION AUDIT: PASS");
            boolean r18Accepted = kbaseProbeAccepted
                    && coreCycle1Accepted && coreCycle2Accepted && normalClearControlAccepted
                    && ahbPassed == 3 && ahbFailed == 0 && ahbBlocked == 0
                    && ahbReusePassed == 3 && ahbReuseFailed == 0 && ahbReuseBlocked == 0
                    && ahbBlobPassed == 9 && ahbBlobFailed == 0 && ahbBlobBlocked == 0
                    && ownedDmaStressPassed == 3 && rawDmaPassed == 9
                    && bufferQueueAccepted && r14Accepted && r15Accepted && execVaAccepted
                    && constantBlendAccepted && swapchainRecreateAccepted;
            tests.append(r18Accepted ? "\nR18 INTEGRATED ACCEPTANCE: PASS" : "\nR18 INTEGRATED ACCEPTANCE: FAIL / BLOCKED")
                    .append(": todos os gates R17 + dois sentidos de blend constante (16 pixels) + duas recriações oldSwapchain + depth + 500 apresentações.\n");
            tests.append("The custom WSI path still copies AHardwareBuffer pixels through CPU to ANativeWindow; this is not zero-copy Android loader WSI.\n");

            } else {
                tests.append("BLOCKED: nenhum driver PanVK foi importado.\n");
                tests.append("A GPU/EGL do sistema será registrada como referência, mas não contará como aprovação do PanVK.\n");
            }

            tests.append("\nPRÓXIMAS ETAPAS APÓS ESTA BATERIA\n");
            tests.append("CONCLUÍDO R18: fatores CONSTANT_COLOR / ONE_MINUS_CONSTANT_COLOR e alpha constantes, ambos os sentidos, 16/16 pixels.\n");
            tests.append("CONCLUÍDO R18: duas substituições de swapchain via oldSwapchain, sem alterar Surface/resolução.\n");
            tests.append("PENDENTE: recriação após resize real da Surface e ciclo onPause/onResume; R18 só valida substituição na mesma resolução.\n");
            tests.append("PENDENTE: soak térmico prolongado e baseline de FPS em janela Android real.\n");
            tests.append("Nenhum jogo, emulador ou benchmark externo é necessário para estes testes.\n");

            runOnUiThread(() -> {
                appendReport(tests.toString());
                nativeTestsRunning = false;
                if (statusView != null) statusView.setText("R18 concluído: consulte os gates R17, blending constante, oldSwapchain, depth e apresentação.");
                Toast.makeText(this, "Bateria R18 concluída. Salve o relatório TXT.",
                        Toast.LENGTH_LONG).show();
            });
        }, "mate9-engine-selftest").start();
    }


    private static String readFileTail(File file, int maxBytes) {
        if (file == null || !file.isFile() || maxBytes <= 0) return "";
        try (RandomAccessFile input = new RandomAccessFile(file, "r")) {
            long length = input.length();
            int amount = (int) Math.min(length, (long) maxBytes);
            byte[] bytes = new byte[amount];
            input.seek(Math.max(0L, length - amount));
            input.readFully(bytes);
            return new String(bytes, java.nio.charset.StandardCharsets.UTF_8);
        } catch (Throwable error) {
            return "";
        }
    }

    private static String summarizeExecVaRegions(String... logs) {
        List<String> regions = new ArrayList<>();
        int entries = 0;
        int sameVa = 0;
        int execZone = 0;
        int initRejected = 0;
        for (String log : logs) {
            if (log == null || log.isEmpty()) continue;
            for (String line : log.split("\\r?\\n")) {
                if (line.contains("MEM_EXEC_INIT failed")) initRejected++;
                if (!line.contains("Mate9 EXEC_VA ")) continue;
                entries++;
                if (line.contains("path=SAME_VA")) sameVa++;
                if (line.contains("path=EXEC_ZONE")) execZone++;
                String marker = "region4g=0x";
                int start = line.indexOf(marker);
                if (start >= 0) {
                    start += marker.length();
                    int end = start;
                    while (end < line.length()
                            && Character.digit(line.charAt(end), 16) >= 0) end++;
                    String region = line.substring(start, end).toLowerCase(Locale.ROOT);
                    if (!region.isEmpty() && !regions.contains(region)) regions.add(region);
                }
            }
        }
        StringBuilder out = new StringBuilder();
        if (entries == 0 || regions.isEmpty()) {
            out.append("EXEC_VA REGION AUDIT: BLOCKED (R17 driver instrumentation unavailable in the captured core logs).\n");
        } else if (regions.size() == 1) {
            out.append("EXEC_VA REGION AUDIT: PASS (").append(entries)
                    .append(" allocations observed in one 4-GiB region 0x")
                    .append(regions.get(0)).append("; SAME_VA=").append(sameVa)
                    .append("; EXEC_ZONE=").append(execZone)
                    .append("). This is an observation of captured allocations, not a guarantee for future allocations.\n");
        } else {
            out.append("EXEC_VA REGION AUDIT: FAIL (").append(regions.size())
                    .append(" distinct 4-GiB regions observed: ").append(regions.toString())
                    .append("; SAME_VA=").append(sameVa).append("; EXEC_ZONE=").append(execZone).append(").\n");
        }
        if (initRejected > 0) {
            out.append("MEM_EXEC_INIT remains rejected in ").append(initRejected)
                    .append(" captured log records; SAME_VA is still a fallback, not a successful MEM_EXEC_INIT implementation.\n");
        } else if (entries > 0) {
            out.append("MEM_EXEC_INIT rejection was not present in the captured core log tails.\n");
        }
        return out.toString();
    }

    private static int countOccurrences(String value, String token) {
        if (value == null || token == null || token.isEmpty()) return 0;
        int count = 0;
        int from = 0;
        while ((from = value.indexOf(token, from)) >= 0) {
            count++;
            from += token.length();
        }
        return count;
    }

    private void runSurfacePresentationTest() {
        if (nativeTestsRunning) {
            Toast.makeText(this, "Já existe um teste PanVK em execução.", Toast.LENGTH_LONG).show();
            return;
        }
        File driver = getImportedDriverFile();
        if (!driver.isFile()) {
            Toast.makeText(this, "Importe o driver PanVK antes do teste.", Toast.LENGTH_LONG).show();
            return;
        }
        if (surfacePreview == null) {
            Toast.makeText(this, "SurfaceView não foi inicializada.", Toast.LENGTH_LONG).show();
            return;
        }

        Surface current = surfacePreview.getHolder().getSurface();
        if (!surfaceAvailable || current == null || !current.isValid()) {
            Toast.makeText(this, "A superfície Android ainda não está pronta. Mantenha o aplicativo em primeiro plano e tente novamente.", Toast.LENGTH_LONG).show();
            return;
        }

        // Keep a strong Java reference for the worker. JNI obtains its own ANativeWindow
        // reference with ANativeWindow_fromSurface and releases it after posting the frames.
        final Surface surface = current;
        nativeTestsRunning = true;

        Toast.makeText(this, "Executando PanVK e apresentando 300 buffers na Surface Android.",
                Toast.LENGTH_LONG).show();

        new Thread(() -> {
            String result;
            try {
                result = nativeRunPanvkTests(driver.getAbsolutePath(), surface, 300);
                result += "\nJava Surface valid after native test: " + surface.isValid() + "\n";
                result += "SurfaceView lifecycle after test: available=" + surfaceAvailable
                        + "; size=" + surfaceWidth + "x" + surfaceHeight + "\n";
            } catch (Throwable error) {
                result = "FAIL: teste de apresentação JNI: " + describe(error) + "\n";
            }

            final String finalResult = result;
            runOnUiThread(() -> {
                appendReport("\n\n============================================================\n");
                appendReport("PANVK ANDROID SURFACE PRESENTATION PROBE\n");
                appendReport("============================================================\n");
                appendReport(finalResult);
                nativeTestsRunning = false;
                Toast.makeText(this, "Teste da Surface concluído. Salve o relatório TXT.",
                        Toast.LENGTH_LONG).show();
            });
        }, "mate9-surface-present").start();
    }


    private void runAndroidWsiPresentTest() {
        if (nativeTestsRunning) {
            Toast.makeText(this, "Já existe um teste nativo em execução.", Toast.LENGTH_LONG).show();
            return;
        }
        File driver = getImportedDriverFile();
        if (!driver.isFile()) {
            Toast.makeText(this, "Importe o driver PanVK R9 antes do teste R10.", Toast.LENGTH_LONG).show();
            return;
        }
        Surface current = surfacePreview == null ? null : surfacePreview.getHolder().getSurface();
        if (!surfaceAvailable || current == null || !current.isValid()) {
            Toast.makeText(this, "Mantenha o aplicativo em primeiro plano até a SurfaceView ficar pronta.", Toast.LENGTH_LONG).show();
            return;
        }

        final Surface surface = current;
        nativeTestsRunning = true;
        if (statusView != null) statusView.setText("Status: R10 criando swapchain e apresentando quadros Vulkan...");
        Toast.makeText(this, "R10: criando VkSwapchainKHR e executando até 500 apresentações.", Toast.LENGTH_LONG).show();
        new Thread(() -> {
            String result;
            try {
                result = nativeRunAndroidWsiPresent(driver.getAbsolutePath(), surface, 500);
                result += "\nJava Surface valid after R10: " + surface.isValid() + "\n";
                result += "SurfaceView lifecycle: available=" + surfaceAvailable
                        + "; size=" + surfaceWidth + "x" + surfaceHeight + "\n";
            } catch (Throwable error) {
                result = "FAIL: R10 Android Vulkan WSI JNI: " + describe(error) + "\n";
            }
            final String finalResult = result;
            runOnUiThread(() -> {
                appendReport("\n\n============================================================\n");
                appendReport("R10 ANDROID VULKAN SWAPCHAIN / PRESENT TEST\n");
                appendReport("============================================================\n");
                appendReport(finalResult);
                nativeTestsRunning = false;
                if (statusView != null) statusView.setText("Status: R10 concluído; confira criação da swapchain, quadros e VkResult.");
                Toast.makeText(this, "R10 concluído. Salve o relatório TXT completo.", Toast.LENGTH_LONG).show();
            });
        }, "mate9-r10-swapchain-present").start();
    }


    private void runAndroidWsiGraphicsTest() {
        if (nativeTestsRunning) {
            Toast.makeText(this, "Já existe um teste nativo em execução.", Toast.LENGTH_LONG).show();
            return;
        }
        File driver = getImportedDriverFile();
        if (!driver.isFile()) {
            Toast.makeText(this, "Importe o driver PanVK R9 antes do teste R11.", Toast.LENGTH_LONG).show();
            return;
        }
        Surface current = surfacePreview == null ? null : surfacePreview.getHolder().getSurface();
        if (!surfaceAvailable || current == null || !current.isValid()) {
            Toast.makeText(this, "Mantenha o aplicativo em primeiro plano até a SurfaceView ficar pronta.", Toast.LENGTH_LONG).show();
            return;
        }

        final Surface surface = current;
        nativeTestsRunning = true;
        if (statusView != null) statusView.setText("Status: R11 criando pipeline gráfica e desenhando na swapchain...");
        Toast.makeText(this, "R11: shaders + VkPipeline + vkCmdDraw + apresentação (até 500 quadros).",
                Toast.LENGTH_LONG).show();
        new Thread(() -> {
            String result;
            try {
                result = nativeRunAndroidWsiGraphics(driver.getAbsolutePath(), surface, 500);
                result += "\nJava Surface valid after R11: " + surface.isValid() + "\n";
                result += "SurfaceView lifecycle: available=" + surfaceAvailable
                        + "; size=" + surfaceWidth + "x" + surfaceHeight + "\n";
            } catch (Throwable error) {
                result = "FAIL: R11 Android Vulkan graphics JNI: " + describe(error) + "\n";
            }
            final String finalResult = result;
            runOnUiThread(() -> {
                appendReport("\n\n============================================================\n");
                appendReport("R11 ANDROID VULKAN SWAPCHAIN GRAPHICS PIPELINE TEST\n");
                appendReport("============================================================\n");
                appendReport(finalResult);
                nativeTestsRunning = false;
                if (statusView != null) statusView.setText("Status: R11 concluído; confira shaders, pipeline, vkCmdDraw e present.");
                Toast.makeText(this, "R11 concluído. Salve o relatório TXT completo.", Toast.LENGTH_LONG).show();
            });
        }, "mate9-r11-swapchain-graphics").start();
    }

    private void runAndroidWsiTextureTest() {
        if (nativeTestsRunning) {
            Toast.makeText(this, "Já existe um teste nativo em execução.", Toast.LENGTH_LONG).show();
            return;
        }
        File driver = getImportedDriverFile();
        if (!driver.isFile()) {
            Toast.makeText(this, "Importe o driver PanVK R9 antes do teste R12.", Toast.LENGTH_LONG).show();
            return;
        }
        Surface current = surfacePreview == null ? null : surfacePreview.getHolder().getSurface();
        if (!surfaceAvailable || current == null || !current.isValid()) {
            Toast.makeText(this, "Mantenha o aplicativo em primeiro plano até a SurfaceView ficar pronta.", Toast.LENGTH_LONG).show();
            return;
        }

        final Surface surface = current;
        nativeTestsRunning = true;
        if (statusView != null) statusView.setText("Status: R12 enviando textura, criando sampler/descriptors e desenhando o quad...");
        Toast.makeText(this, "R12: upload de textura + sampler + descriptor set + amostragem no shader (até 500 quadros).",
                Toast.LENGTH_LONG).show();
        new Thread(() -> {
            String result;
            try {
                result = nativeRunAndroidWsiTexture(driver.getAbsolutePath(), surface, 500);
                result += "\nJava Surface valid after R12: " + surface.isValid() + "\n";
                result += "SurfaceView lifecycle: available=" + surfaceAvailable
                        + "; size=" + surfaceWidth + "x" + surfaceHeight + "\n";
            } catch (Throwable error) {
                result = "FAIL: R12 Android Vulkan texture JNI: " + describe(error) + "\n";
            }
            final String finalResult = result;
            runOnUiThread(() -> {
                appendReport("\n\n============================================================\n");
                appendReport("R12 ANDROID VULKAN TEXTURE SAMPLING TEST\n");
                appendReport("============================================================\n");
                appendReport(finalResult);
                nativeTestsRunning = false;
                if (statusView != null) statusView.setText("Status: R12 concluído; confira upload, layout, sampler, descriptor, draw e present.");
                Toast.makeText(this, "R12 concluído. Salve o relatório TXT completo.", Toast.LENGTH_LONG).show();
            });
        }, "mate9-r12-texture-sampling").start();
    }

    private void runAndroidWsiTextureReadbackTest() {
        if (nativeTestsRunning) {
            Toast.makeText(this, "Já existe um teste nativo em execução.", Toast.LENGTH_LONG).show();
            return;
        }
        File driver = getImportedDriverFile();
        if (!driver.isFile()) {
            Toast.makeText(this, "Importe o driver PanVK R9 antes do teste R13.", Toast.LENGTH_LONG).show();
            return;
        }
        Surface current = surfacePreview == null ? null : surfacePreview.getHolder().getSurface();
        if (!surfaceAvailable || current == null || !current.isValid()) {
            Toast.makeText(this, "Mantenha o aplicativo em primeiro plano até a SurfaceView ficar pronta.", Toast.LENGTH_LONG).show();
            return;
        }

        final Surface surface = current;
        nativeTestsRunning = true;
        if (statusView != null) statusView.setText("Status: R13 enviando textura, criando sampler/descriptors e desenhando o quad...");
        Toast.makeText(this, "R13: upload de textura + sampler + descriptor set + amostragem no shader + leitura numérica da GPU (até 500 quadros).",
                Toast.LENGTH_LONG).show();
        new Thread(() -> {
            String result;
            try {
                result = nativeRunAndroidWsiTextureReadback(driver.getAbsolutePath(), surface, 500);
                result += "\nJava Surface valid after R13: " + surface.isValid() + "\n";
                result += "SurfaceView lifecycle: available=" + surfaceAvailable
                        + "; size=" + surfaceWidth + "x" + surfaceHeight + "\n";
            } catch (Throwable error) {
                result = "FAIL: R13 Android Vulkan texture JNI: " + describe(error) + "\n";
            }
            final String finalResult = result;
            runOnUiThread(() -> {
                appendReport("\n\n============================================================\n");
                appendReport("R13 ANDROID VULKAN TEXTURE SAMPLING TEST\n");
                appendReport("============================================================\n");
                appendReport(finalResult);
                nativeTestsRunning = false;
                if (statusView != null) statusView.setText("Status: R13 concluído; confira readback numérico, pixels RGBA e apresentação.");
                Toast.makeText(this, "R13 concluído. Salve o relatório TXT completo.", Toast.LENGTH_LONG).show();
            });
        }, "mate9-r13-texture-sampling").start();
    }

    private void runAndroidWsiBlendReadbackTest() {
        if (nativeTestsRunning) {
            Toast.makeText(this, "Já existe um teste nativo em execução.", Toast.LENGTH_LONG).show();
            return;
        }
        File driver = getImportedDriverFile();
        if (!driver.isFile()) {
            Toast.makeText(this, "Importe o driver PanVK R9 antes do teste R14.", Toast.LENGTH_LONG).show();
            return;
        }
        Surface current = surfacePreview == null ? null : surfacePreview.getHolder().getSurface();
        if (!surfaceAvailable || current == null || !current.isValid()) {
            Toast.makeText(this, "Mantenha o aplicativo em primeiro plano até a SurfaceView ficar pronta.", Toast.LENGTH_LONG).show();
            return;
        }

        final Surface surface = current;
        nativeTestsRunning = true;
        if (statusView != null) statusView.setText("Status: R14 enviando textura, criando sampler/descriptors e desenhando o quad...");
        Toast.makeText(this, "R14: upload de textura + sampler + descriptor set + amostragem no shader + leitura numérica da GPU (até 500 quadros).",
                Toast.LENGTH_LONG).show();
        new Thread(() -> {
            String result;
            try {
                result = nativeRunAndroidWsiBlendReadback(driver.getAbsolutePath(), surface, 500);
                result += "\nJava Surface valid after R14: " + surface.isValid() + "\n";
                result += "SurfaceView lifecycle: available=" + surfaceAvailable
                        + "; size=" + surfaceWidth + "x" + surfaceHeight + "\n";
            } catch (Throwable error) {
                result = "FAIL: R14 Android Vulkan texture JNI: " + describe(error) + "\n";
            }
            final String finalResult = result;
            runOnUiThread(() -> {
                appendReport("\n\n============================================================\n");
                appendReport("R14 ANDROID VULKAN TEXTURE SAMPLING TEST\n");
                appendReport("============================================================\n");
                appendReport(finalResult);
                nativeTestsRunning = false;
                if (statusView != null) statusView.setText("Status: R14 concluído; confira readback numérico, pixels RGBA e apresentação.");
                Toast.makeText(this, "R14 concluído. Salve o relatório TXT completo.", Toast.LENGTH_LONG).show();
            });
        }, "mate9-r14-alpha-blending").start();
    }

    private void runAndroidWsiDepthReadbackTest() {
        if (nativeTestsRunning) {
            Toast.makeText(this, "Já existe um teste nativo em execução.", Toast.LENGTH_LONG).show();
            return;
        }
        File driver = getImportedDriverFile();
        if (!driver.isFile()) {
            Toast.makeText(this, "Importe o driver PanVK R9 antes do teste R15.", Toast.LENGTH_LONG).show();
            return;
        }
        Surface current = surfacePreview == null ? null : surfacePreview.getHolder().getSurface();
        if (!surfaceAvailable || current == null || !current.isValid()) {
            Toast.makeText(this, "Mantenha o aplicativo em primeiro plano até a SurfaceView ficar pronta.", Toast.LENGTH_LONG).show();
            return;
        }

        final Surface surface = current;
        nativeTestsRunning = true;
        if (statusView != null) statusView.setText("Status: R15 enviando textura, criando sampler/descriptors e desenhando o quad...");
        Toast.makeText(this, "R15: upload de textura + sampler + descriptor set + amostragem no shader + leitura numérica da GPU (até 500 quadros).",
                Toast.LENGTH_LONG).show();
        new Thread(() -> {
            String result;
            try {
                result = nativeRunAndroidWsiDepthReadback(driver.getAbsolutePath(), surface, 500);
                result += "\nJava Surface valid after R15: " + surface.isValid() + "\n";
                result += "SurfaceView lifecycle: available=" + surfaceAvailable
                        + "; size=" + surfaceWidth + "x" + surfaceHeight + "\n";
            } catch (Throwable error) {
                result = "FAIL: R15 Android Vulkan depth JNI: " + describe(error) + "\n";
            }
            final String finalResult = result;
            runOnUiThread(() -> {
                appendReport("\n\n============================================================\n");
                appendReport("R15 ANDROID VULKAN TEXTURE SAMPLING TEST\n");
                appendReport("============================================================\n");
                appendReport(finalResult);
                nativeTestsRunning = false;
                if (statusView != null) statusView.setText("Status: R15 concluído; confira readback numérico, pixels RGBA e apresentação.");
                Toast.makeText(this, "R15 concluído. Salve o relatório TXT completo.", Toast.LENGTH_LONG).show();
            });
        }, "mate9-r15-depth-testing").start();
    }

    private void runAndroidWsiAudit() {
        if (nativeTestsRunning) {
            Toast.makeText(this, "Já existe um teste nativo em execução.", Toast.LENGTH_LONG).show();
            return;
        }
        File driver = getImportedDriverFile();
        if (!driver.isFile()) {
            Toast.makeText(this, "Importe o driver PanVK antes da auditoria WSI.", Toast.LENGTH_LONG).show();
            return;
        }
        Surface current = surfacePreview == null ? null : surfacePreview.getHolder().getSurface();
        if (!surfaceAvailable || current == null || !current.isValid()) {
            Toast.makeText(this, "Mantenha o aplicativo em primeiro plano até a SurfaceView ficar pronta.", Toast.LENGTH_LONG).show();
            return;
        }

        final Surface surface = current;
        nativeTestsRunning = true;
        if (statusView != null) statusView.setText("Status: auditando extensões Vulkan Android WSI...");
        new Thread(() -> {
            String result;
            try {
                result = nativeProbeAndroidWsi(driver.getAbsolutePath(), surface);
            } catch (Throwable error) {
                result = "FAIL: R8 Android WSI audit JNI: " + describe(error) + "\n";
            }
            final String finalResult = result;
            runOnUiThread(() -> {
                appendReport("\n\n============================================================\n");
                appendReport("R8 ANDROID VULKAN WSI CAPABILITY AUDIT\n");
                appendReport("============================================================\n");
                appendReport(finalResult);
                nativeTestsRunning = false;
                if (statusView != null) statusView.setText("Status: auditoria WSI concluída; consulte os requisitos ausentes.");
                Toast.makeText(this, "Auditoria WSI concluída. Salve o resumo curto.", Toast.LENGTH_LONG).show();
            });
        }, "mate9-r8-wsi-audit").start();
    }

    private void runAhbImportProbe() {
        if (nativeTestsRunning) {
            Toast.makeText(this, "Já existe um teste nativo em execução.", Toast.LENGTH_LONG).show();
            return;
        }
        File driver = getImportedDriverFile();
        if (!driver.isFile()) {
            Toast.makeText(this, "Importe o driver PanVK antes do teste.", Toast.LENGTH_LONG).show();
            return;
        }

        nativeTestsRunning = true;
        Toast.makeText(this, "Testando AHardwareBuffer e importação pelo PanVK.",
                Toast.LENGTH_LONG).show();
        new Thread(() -> {
            String result;
            try {
                result = nativeProbeAhb(driver.getAbsolutePath());
            } catch (Throwable error) {
                result = "FAIL: AHardwareBuffer/PanVK JNI probe: " + describe(error) + "\n";
            }
            final String finalResult = result;
            runOnUiThread(() -> {
                appendReport("\n\n============================================================\n");
                appendReport("ANDROID HARDWARE BUFFER / PANVK IMPORT PROBE\n");
                appendReport("============================================================\n");
                appendReport(finalResult);
                nativeTestsRunning = false;
                Toast.makeText(this, "Teste AHardwareBuffer concluído. Salve o TXT.",
                        Toast.LENGTH_LONG).show();
            });
        }, "mate9-ahb-probe").start();
    }

    private void appendReport(String text) {
        report += text;
        if (reportView != null) reportView.setText(report);
    }

    private void saveSummaryReport() {
        Intent intent = new Intent(Intent.ACTION_CREATE_DOCUMENT);
        intent.addCategory(Intent.CATEGORY_OPENABLE);
        intent.setType("text/plain");
        intent.putExtra(Intent.EXTRA_TITLE, "00_RESUMO_MATE9_VULKAN.txt");
        try {
            startActivityForResult(intent, 704);
        } catch (Throwable error) {
            Toast.makeText(this, "Não foi possível abrir o salvamento: " + describe(error),
                    Toast.LENGTH_LONG).show();
        }
    }

    private void saveSplitReportZip() {
        Intent intent = new Intent(Intent.ACTION_CREATE_DOCUMENT);
        intent.addCategory(Intent.CATEGORY_OPENABLE);
        intent.setType("application/zip");
        intent.putExtra(Intent.EXTRA_TITLE, "MATE9_VULKAN_RELATORIOS_DIVIDIDOS.zip");
        try {
            startActivityForResult(intent, 703);
        } catch (Throwable error) {
            Toast.makeText(this, "Não foi possível abrir o salvamento ZIP: " + describe(error),
                    Toast.LENGTH_LONG).show();
        }
    }

    private String buildSummaryReport() {
        String[] lines = report.split("\\r?\\n");
        StringBuilder summary = new StringBuilder();
        summary.append("MATE 9 VULKAN ENGINE - RESUMO CONSOLIDADO\n");
        summary.append("Gerado em: ").append(new Date()).append('\n');
        summary.append("Pacote: ").append(getPackageName()).append('\n');
        summary.append("Dispositivo: ").append(Build.MANUFACTURER).append(' ')
                .append(Build.MODEL).append("; Android ").append(Build.VERSION.RELEASE)
                .append("; API ").append(Build.VERSION.SDK_INT).append('\n');
        summary.append("ABI: ").append(join(Build.SUPPORTED_ABIS)).append('\n');
        summary.append("Tamanho do relatório integral: ")
                .append(report.getBytes(java.nio.charset.StandardCharsets.UTF_8).length)
                .append(" bytes\n\n");
        int pass = 0, fail = 0, blocked = 0;
        for (String line : lines) {
            String trimmed = line.trim();
            if (trimmed.startsWith("PASS")) pass++;
            else if (trimmed.startsWith("FAIL")) fail++;
            else if (trimmed.startsWith("BLOCKED")) blocked++;
        }
        summary.append("CONTAGEM DE RESULTADOS (linhas iniciadas por PASS/FAIL/BLOCKED)\n");
        summary.append("PASS=").append(pass).append(" | FAIL=").append(fail)
                .append(" | BLOCKED=").append(blocked).append("\n\n");
        summary.append("IDENTIFICAÇÃO / CONTEXTO INICIAL\n");
        int initialLimit = Math.min(lines.length, 35);
        for (int i = 0; i < initialLimit; i++) summary.append(lines[i]).append('\n');
        summary.append("\nRESULTADOS E ALERTAS IMPORTANTES\n");
        int emitted = 0;
        for (String line : lines) {
            String trimmed = line.trim();
            boolean relevant = trimmed.startsWith("PASS") || trimmed.startsWith("FAIL")
                    || trimmed.startsWith("BLOCKED") || trimmed.startsWith("WARN")
                    || trimmed.startsWith("R7 ") || trimmed.contains("R7 PANVK-OWNED")
                    || trimmed.contains("STRESS SUMMARY") || trimmed.contains("acceptance:");
            if (!relevant || trimmed.isEmpty()) continue;
            summary.append(trimmed).append('\n');
            emitted++;
            if (emitted >= 350 || summary.length() >= 80 * 1024) {
                summary.append("[Resumo limitado para facilitar o envio; consulte o ZIP para os logs completos.]\n");
                break;
            }
        }
        summary.append("\nIMPORTANTE: resumo automático por marcadores. PASS/FAIL/BLOCKED devem ser interpretados junto do contexto técnico.\n");
        summary.append("Envie este arquivo primeiro. Se necessário, envie o ZIP dividido ou apenas a parte solicitada.\n");
        return summary.toString();
    }

    private static List<String> splitReportIntoParts(String source, int maxBytes) {
        List<String> parts = new ArrayList<>();
        StringBuilder current = new StringBuilder();
        int currentBytes = 0;
        String[] lines = source.split("(?<=\\n)", -1);
        for (String line : lines) {
            int lineBytes = line.getBytes(java.nio.charset.StandardCharsets.UTF_8).length;
            if (current.length() > 0 && currentBytes + lineBytes > maxBytes) {
                parts.add(current.toString());
                current.setLength(0);
                currentBytes = 0;
            }
            if (lineBytes > maxBytes) {
                int start = 0;
                while (start < line.length()) {
                    int end = Math.min(line.length(), start + maxBytes / 2);
                    String piece = line.substring(start, end);
                    if (current.length() > 0 && currentBytes
                            + piece.getBytes(java.nio.charset.StandardCharsets.UTF_8).length > maxBytes) {
                        parts.add(current.toString());
                        current.setLength(0);
                        currentBytes = 0;
                    }
                    current.append(piece);
                    currentBytes += piece.getBytes(java.nio.charset.StandardCharsets.UTF_8).length;
                    start = end;
                }
            } else {
                current.append(line);
                currentBytes += lineBytes;
            }
        }
        if (current.length() > 0 || parts.isEmpty()) parts.add(current.toString());
        return parts;
    }

    private static void addZipTextEntry(ZipOutputStream zip, String name, String content)
            throws IOException {
        zip.putNextEntry(new ZipEntry(name));
        zip.write(content.getBytes(java.nio.charset.StandardCharsets.UTF_8));
        zip.closeEntry();
    }

    private static String classifyReportChunk(String chunk) {
        String lower = chunk.toLowerCase(Locale.ROOT);
        if (lower.contains("mesa / panvk internal driver log") || lower.contains("mesa log snapshot")
                || lower.contains("mesa: warning") || lower.contains("mesa: info")) return "08_LOGS_MESA_PANVK";
        if (lower.contains("ahardwarebuffer") || lower.contains("ahb ") || lower.contains("dma-buf")
                || lower.contains("dma_buf") || lower.contains("gpu_data_buffer") || lower.contains("blob gpu"))
            return "04_AHB_DMABUF_BLOB";
        if (lower.contains("kbase") || lower.contains("exec_va") || lower.contains("mem_exec_init")
                || lower.contains("executable va")) return "03_KBASE_EXEC_VA";
        if (lower.contains("wsi") || lower.contains("swapchain") || lower.contains("surface")
                || lower.contains("bufferqueue") || lower.contains("presentation") || lower.contains("present test"))
            return "05_WSI_SURFACE_SWAPCHAIN";
        if (lower.contains("depth") || lower.contains("blend") || lower.contains("graphics")
                || lower.contains("texture") || lower.contains("readback") || lower.contains("compute")
                || lower.contains("pipeline")) return "06_GPU_COMPUTE_GRAPHICS";
        if (lower.contains("android / build") || lower.contains("cpu details") || lower.contains("memory summary")
                || lower.contains("selected system") || lower.contains("system egl")
                || lower.contains("system gpu libraries") || lower.contains("graphics features")
                || lower.contains("limitations") || lower.contains("selinux")) return "01_DISPOSITIVO_ANDROID";
        return "99_OUTROS_CONTEXTO";
    }

    private static java.util.LinkedHashMap<String, StringBuilder> groupReportSections(String source) {
        java.util.LinkedHashMap<String, StringBuilder> groups = new java.util.LinkedHashMap<>();
        String[] chunks = source.split("(?m)(?=^={10,}\\s*$)", -1);
        for (String chunk : chunks) {
            if (chunk.length() == 0) continue;
            String key = classifyReportChunk(chunk);
            StringBuilder target = groups.get(key);
            if (target == null) { target = new StringBuilder(); groups.put(key, target); }
            target.append(chunk);
            if (!chunk.endsWith("\\n")) target.append('\\n');
        }
        return groups;
    }

    private void writeSplitReportZip(Uri uri) throws IOException {
        try (OutputStream output = getContentResolver().openOutputStream(uri, "wt")) {
            if (output == null) throw new IOException("O provedor não abriu o arquivo ZIP.");
            try (ZipOutputStream zip = new ZipOutputStream(output)) {
                java.util.LinkedHashMap<String, StringBuilder> groups = groupReportSections(report);
                StringBuilder index = new StringBuilder();
                index.append("MATE 9 VULKAN ENGINE - ARQUIVOS DE RESULTADOS SEPARADOS\\n");
                index.append("Gerado em: ").append(new Date()).append('\\n');
                index.append("Dispositivo: ").append(Build.MODEL).append(" / Android ")
                        .append(Build.VERSION.RELEASE).append(" (API ").append(Build.VERSION.SDK_INT).append(")\\n");
                index.append("Relatório integral original preservado em grupos temáticos.\\n\\n");
                index.append(buildSummaryReport()).append("\\nARQUIVOS DO PACOTE\\n");
                for (java.util.Map.Entry<String, StringBuilder> entry : groups.entrySet()) {
                    int bytes = entry.getValue().toString().getBytes(java.nio.charset.StandardCharsets.UTF_8).length;
                    index.append(entry.getKey()).append(".txt — ").append(bytes).append(" bytes\\n");
                }
                addZipTextEntry(zip, "00_INDICE_E_RESUMO.txt", index.toString());
                addZipTextEntry(zip, "LEIA-ME.txt",
                        "Envie primeiro 00_INDICE_E_RESUMO.txt.\\n"
                        + "Depois envie somente o arquivo do grupo relacionado ao problema.\\n"
                        + "As seções originais são preservadas; nenhum trecho é descartado.\\n"
                        + "Conteúdo não classificado fica em 99_OUTROS_CONTEXTO.txt.\\n");
                for (java.util.Map.Entry<String, StringBuilder> entry : groups.entrySet())
                    addZipTextEntry(zip, entry.getKey() + ".txt", entry.getValue().toString());
                zip.finish();
            }
        }
    }

    private void saveReport() {
        Intent intent = new Intent(Intent.ACTION_CREATE_DOCUMENT);
        intent.addCategory(Intent.CATEGORY_OPENABLE);
        intent.setType("text/plain");
        intent.putExtra(Intent.EXTRA_TITLE, "mate9-vulkan-diagnostics-completo.txt");
        try {
            startActivityForResult(intent, REQUEST_CREATE_REPORT);
        } catch (Throwable error) {
            Toast.makeText(this, "Não foi possível abrir o salvamento: " + describe(error),
                    Toast.LENGTH_LONG).show();
        }
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        if (resultCode != RESULT_OK || data == null || data.getData() == null) return;

        Uri uri = data.getData();
        if (requestCode == REQUEST_CREATE_REPORT || requestCode == 704) {
            try (OutputStream output = getContentResolver().openOutputStream(uri, "wt")) {
                if (output == null) throw new IOException("The selected document provider returned no output stream");
                String content = requestCode == 704 ? buildSummaryReport() : report;
                output.write(content.getBytes(java.nio.charset.StandardCharsets.UTF_8));
                output.flush();
                Toast.makeText(this, requestCode == 704 ? "Resumo curto salvo." : "Relatório completo salvo.",
                        Toast.LENGTH_LONG).show();
            } catch (Throwable error) {
                Toast.makeText(this, "Falha ao salvar TXT: " + describe(error),
                        Toast.LENGTH_LONG).show();
            }
        } else if (requestCode == 703) {
            try {
                writeSplitReportZip(uri);
                Toast.makeText(this, "Pacote ZIP com resumo e partes do relatório salvo.",
                        Toast.LENGTH_LONG).show();
            } catch (Throwable error) {
                Toast.makeText(this, "Falha ao salvar ZIP: " + describe(error),
                        Toast.LENGTH_LONG).show();
            }
        } else if (requestCode == REQUEST_IMPORT_DRIVER) {
            importDriverFromUri(uri);
        }
    }

    private static void appendEglRenderer(StringBuilder out) {
        EGLDisplay display = EGL14.EGL_NO_DISPLAY;
        EGLContext context = EGL14.EGL_NO_CONTEXT;
        EGLSurface surface = EGL14.EGL_NO_SURFACE;
        boolean initialized = false;
        try {
            display = EGL14.eglGetDisplay(EGL14.EGL_DEFAULT_DISPLAY);
            if (display == EGL14.EGL_NO_DISPLAY) {
                throw new IllegalStateException("eglGetDisplay failed");
            }
            int[] version = new int[2];
            if (!EGL14.eglInitialize(display, version, 0, version, 1)) {
                throw new IllegalStateException("eglInitialize failed: " + eglError());
            }
            initialized = true;

            int[] configAttributes = {
                    EGL14.EGL_RENDERABLE_TYPE, EGL14.EGL_OPENGL_ES2_BIT,
                    EGL14.EGL_SURFACE_TYPE, EGL14.EGL_PBUFFER_BIT,
                    EGL14.EGL_RED_SIZE, 8,
                    EGL14.EGL_GREEN_SIZE, 8,
                    EGL14.EGL_BLUE_SIZE, 8,
                    EGL14.EGL_NONE
            };
            EGLConfig[] configs = new EGLConfig[1];
            int[] configCount = new int[1];
            if (!EGL14.eglChooseConfig(display, configAttributes, 0,
                    configs, 0, 1, configCount, 0) || configCount[0] < 1) {
                throw new IllegalStateException("eglChooseConfig failed: " + eglError());
            }

            int[] contextAttributes = {
                    EGL14.EGL_CONTEXT_CLIENT_VERSION, 2,
                    EGL14.EGL_NONE
            };
            context = EGL14.eglCreateContext(display, configs[0],
                    EGL14.EGL_NO_CONTEXT, contextAttributes, 0);
            if (context == EGL14.EGL_NO_CONTEXT) {
                throw new IllegalStateException("eglCreateContext failed: " + eglError());
            }

            int[] surfaceAttributes = {
                    EGL14.EGL_WIDTH, 1, EGL14.EGL_HEIGHT, 1, EGL14.EGL_NONE
            };
            surface = EGL14.eglCreatePbufferSurface(display, configs[0],
                    surfaceAttributes, 0);
            if (surface == EGL14.EGL_NO_SURFACE) {
                throw new IllegalStateException("eglCreatePbufferSurface failed: " + eglError());
            }
            if (!EGL14.eglMakeCurrent(display, surface, surface, context)) {
                throw new IllegalStateException("eglMakeCurrent failed: " + eglError());
            }

            line(out, "EGL version", EGL14.eglQueryString(display, EGL14.EGL_VERSION));
            line(out, "EGL vendor", EGL14.eglQueryString(display, EGL14.EGL_VENDOR));
            line(out, "GL vendor", GLES20.glGetString(GLES20.GL_VENDOR));
            line(out, "GL renderer", GLES20.glGetString(GLES20.GL_RENDERER));
            line(out, "GL version", GLES20.glGetString(GLES20.GL_VERSION));
        } catch (Throwable error) {
            out.append("EGL renderer probe failed: ").append(describe(error)).append('\n');
        } finally {
            if (display != EGL14.EGL_NO_DISPLAY) {
                if (surface != EGL14.EGL_NO_SURFACE) EGL14.eglDestroySurface(display, surface);
                if (context != EGL14.EGL_NO_CONTEXT) EGL14.eglDestroyContext(display, context);
                if (initialized) {
                    EGL14.eglMakeCurrent(display, EGL14.EGL_NO_SURFACE,
                            EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_CONTEXT);
                    EGL14.eglTerminate(display);
                }
            }
        }
    }

    private static String eglError() {
        return String.format(Locale.ROOT, "0x%04x", EGL14.eglGetError());
    }

    private void testKbase() {
        if (nativeTestsRunning) {
            Toast.makeText(this, "A bateria completa já está em execução.", Toast.LENGTH_LONG).show();
            return;
        }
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
        appendReport(result.toString());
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

package com.winlator;

import android.Manifest;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.graphics.Color;
import android.os.Bundle;
import android.view.Gravity;
import android.view.View;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.TextView;

import androidx.appcompat.app.AppCompatActivity;
import androidx.core.app.ActivityCompat;
import androidx.core.content.ContextCompat;
import androidx.preference.PreferenceManager;

import com.winlator.container.Container;
import com.winlator.container.ContainerManager;
import com.winlator.core.FileUtils;
import com.winlator.xenvironment.RootFS;
import com.winlator.xenvironment.RootFSInstaller;
import com.winlator.xr.XrLaunch;

import org.json.JSONObject;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.Executors;

/**
 * Icone "Call of Cthulhu VR": prepara tudo sozinho e entra no jogo.
 * Pasta do jogo (GOG 1.0(A) + HD Patch): Download/CoC, o drive D: do Wine.
 * Cada etapa e repetivel e so faz o que falta; depois do primeiro preparo abre direto o jogo.
 */
public class CocSetupActivity extends AppCompatActivity {
    private static final String GAME_FOLDER = "CoC";
    private static final long EXE_SIZE = 2961408L;       // CoCMainWin32.exe do GOG 1.0(A)
    private static final String CONTAINER_NAME = "CoC VR";
    private static final String SHORTCUT_NAME = "CoC VR.desktop";
    private static final String[] MOD_FILES = {"cocvr.asi", "torch.obj"};   // em Engine/scripts
    private static final int REQ_STORAGE = 77;

    private TextView title, status, detail;
    private ProgressBar bar;
    private Button retry;
    private volatile boolean running = false;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        buildUi();
    }

    @Override
    protected void onResume() {
        super.onResume();
        startSetup();
    }

    private void buildUi() {
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setGravity(Gravity.CENTER);
        root.setPadding(80, 60, 80, 60);
        root.setBackgroundColor(Color.parseColor("#14161a"));

        title = text(34, Color.WHITE, "Call of Cthulhu VR");
        status = text(24, Color.parseColor("#9ecbff"), "");
        detail = text(18, Color.LTGRAY, "");
        bar = new ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal);
        bar.setMax(100);
        retry = new Button(this);
        retry.setText("Verificar de novo");
        retry.setVisibility(View.GONE);
        retry.setOnClickListener(v -> startSetup());

        root.addView(title);
        root.addView(status);
        root.addView(bar, new LinearLayout.LayoutParams(900, 40));
        root.addView(detail);
        root.addView(retry);
        setContentView(root);
    }

    private TextView text(int sp, int color, String s) {
        TextView t = new TextView(this);
        t.setTextSize(sp);
        t.setTextColor(color);
        t.setText(s);
        t.setGravity(Gravity.CENTER);
        t.setPadding(0, 16, 0, 16);
        return t;
    }

    // ---------- UI helpers ----------
    private void setStatus(String s, int percent) {
        runOnUiThread(() -> {
            status.setText(s);
            if (percent < 0) bar.setIndeterminate(true);
            else { bar.setIndeterminate(false); bar.setProgress(percent); }
        });
    }

    private void fail(String s, String d) {
        running = false;
        runOnUiThread(() -> {
            status.setText(s);
            detail.setText(d);
            bar.setVisibility(View.GONE);
            retry.setVisibility(View.VISIBLE);
        });
    }

    private File gameDir() {
        return new File(android.os.Environment.getExternalStorageDirectory(), "Download/" + GAME_FOLDER);
    }

    // ---------- fluxo ----------
    private void startSetup() {
        if (running) return;
        if (ContextCompat.checkSelfPermission(this, Manifest.permission.WRITE_EXTERNAL_STORAGE) != PackageManager.PERMISSION_GRANTED) {
            status.setText("Permita o acesso aos arquivos");
            detail.setText("Aceite o pedido de armazenamento que vai aparecer.");
            ActivityCompat.requestPermissions(this, new String[]{
                Manifest.permission.READ_EXTERNAL_STORAGE, Manifest.permission.WRITE_EXTERNAL_STORAGE}, REQ_STORAGE);
            return;
        }
        running = true;
        retry.setVisibility(View.GONE);
        bar.setVisibility(View.VISIBLE);
        detail.setText("");
        Executors.newSingleThreadExecutor().execute(this::runSetup);
    }

    @Override
    public void onRequestPermissionsResult(int code, String[] perms, int[] results) {
        super.onRequestPermissionsResult(code, perms, results);
        if (code != REQ_STORAGE) return;
        if (results.length > 0 && results[0] == PackageManager.PERMISSION_GRANTED) startSetup();
        else fail("Sem acesso aos arquivos",
            "Conceda em Configuracoes > Apps > Call of Cthulhu VR > Permissoes > Armazenamento, e toque em Verificar de novo.");
    }

    private void runSetup() {
        try {
            // 1. jogo na pasta
            File game = gameDir();
            File exe = new File(game, "Engine/CoCMainWin32.exe");
            if (!exe.isFile()) {
                fail("Falta copiar o jogo",
                    "Copie a pasta do jogo (GOG, com o HD Patch) para:\n" + game.getPath() +
                    "\n\nO arquivo deve ficar em:\n" + exe.getPath() + "\n\nDepois toque em Verificar de novo.");
                return;
            }
            if (exe.length() != EXE_SIZE) {
                fail("Versao do jogo nao suportada",
                    "So funciona com a versao GOG 1.0(A) (CoCMainWin32.exe de " + EXE_SIZE + " bytes; o seu tem " + exe.length() + ").");
                return;
            }
            if (!new File(game, "Engine/dinput8.dll").isFile()) {
                fail("Falta o HD Patch",
                    "Engine/dinput8.dll nao existe. Instale o HD Patch 1.3 no jogo (no PC) antes de copiar a pasta.");
                return;
            }

            // 2. sistema Wine
            RootFS rootFS = RootFS.find(this);
            if (!rootFS.isValid() || rootFS.getVersion() < RootFSInstaller.LATEST_VERSION) {
                setStatus("Instalando o sistema Wine (so na primeira vez)", 0);
                boolean ok = RootFSInstaller.installBlocking(this, p -> setStatus("Instalando o sistema Wine (so na primeira vez)", p));
                if (!ok) { fail("Falha ao instalar o sistema Wine", "Libere espaco no Quest e toque em Verificar de novo."); return; }
            }

            // 3. conteiner + atalho
            setStatus("Preparando o conteiner", -1);
            Container container = ensureContainer();
            if (container == null) { fail("Falha ao criar o conteiner", "Libere espaco no Quest e toque em Verificar de novo."); return; }
            File shortcut = ensureShortcut(container);
            ensureGameRegistry(container);

            // 4. mod e ajustes do jogo
            setStatus("Aplicando o mod", -1);
            syncMod(game);
            tweakGame(game);

            PreferenceManager.getDefaultSharedPreferences(this).edit().putBoolean(XrLaunch.PREF_XR_MODE, true).apply();

            // 5. jogar
            setStatus("Abrindo o jogo", 100);
            running = false;
            runOnUiThread(() -> {
                Intent intent = new Intent(this, com.winlator.XrDisplayActivity.class);
                intent.putExtra("container_id", container.id);
                intent.putExtra("shortcut_path", shortcut.getPath());
                intent.putExtra("coc_standalone", true);
                XrLaunch.start(this, intent);
            });
        }
        catch (Exception e) {
            fail("Erro no preparo", e.toString());
        }
    }

    private Container ensureContainer() throws InterruptedException {
        ContainerManager manager = new ContainerManager(this);
        for (Container c : manager.getContainers()) if (CONTAINER_NAME.equals(c.getName())) { manager.activateContainer(c); return c; }
        try {
            JSONObject data = new JSONObject();
            data.put("name", CONTAINER_NAME);
            data.put("screenSize", "1024x768");
            data.put("envVars", "ZINK_DESCRIPTORS=lazy ZINK_DEBUG=compact MESA_SHADER_CACHE_DISABLE=false MESA_SHADER_CACHE_MAX_SIZE=512MB mesa_glthread=true WINEESYNC=1 TU_DEBUG=noconform WINEDLLOVERRIDES=dinput8=n,b DXVK_CONFIG_FILE=D:/CoC/Engine/dxvk.conf");
            data.put("cpuList", "0,1,2,3,4,5,6,7");
            data.put("cpuListWoW64", "0,1,2,3,4,5,6,7");
            data.put("graphicsDriver", "vortek,gladio");
            data.put("dxwrapper", "dxvk");
            data.put("audioDriver", "alsa");
            data.put("wincomponents", "direct3d=1,directsound=1,directmusic=1,directshow=0,directplay=0,xaudio=1,vcrun2005=0,vcrun2010=1,wmdecoder=1");
            data.put("drives", "D:/storage/emulated/0/DownloadE:/data/data/com.winlator/storage");
            data.put("hudMode", 0);
            data.put("startupSelection", 1);
            data.put("box64Preset", "PERFORMANCE");
            final Container[] out = new Container[1];
            CountDownLatch latch = new CountDownLatch(1);
            runOnUiThread(() -> manager.createContainerAsync(data, c -> { out[0] = c; latch.countDown(); }));
            latch.await();
            if (out[0] != null) manager.activateContainer(out[0]);
            return out[0];
        }
        catch (org.json.JSONException e) { return null; }
    }

    private File ensureShortcut(Container container) throws IOException {
        File dir = new File(container.getRootDir(), ".wine/drive_c/users/xuser/Desktop");
        dir.mkdirs();
        File f = new File(dir, SHORTCUT_NAME);
        String content = "[Desktop Entry]\nName=CoC VR\n" +
            "Exec=env WINEPREFIX=\"/home/xuser/.wine\" wine D:\\\\\\\\CoC\\\\\\\\Engine\\\\\\\\CoCMainWin32.exe\n" +
            "Type=Application\nStartupNotify=true\nPath=D:\\\\\\\\CoC\\\\\\\\Engine\n";
        if (!f.isFile() || !content.equals(FileUtils.readString(f))) FileUtils.writeString(f, content);
        return f;
    }

    /**
     * Chave que o launcher do jogo grava na primeira execucao. Sem ela o CoCMainWin32 chama o
     * CoCDCoTELauncher (tela de configuracao) e o jogo nunca inicia.
     */
    private void ensureGameRegistry(Container container) {
        File userReg = new File(container.getRootDir(), ".wine/user.reg");
        String key = "Software\\Bethesda Softworks\\Call Of Cthulhu DCoTE\\Settings";
        try (com.winlator.core.WineRegistryEditor ed = new com.winlator.core.WineRegistryEditor(userReg)) {
            ed.setCreateKeyIfNotExist(true);
            if (ed.getDwordValue(key, "VideoModeSet") != null) return;
            ed.setDwordValue(key, "ActivateSubtitles", 2);
            ed.setDwordValue(key, "Adapter", 0);
            ed.setStringValue(key, "AdapterName", "Vortek (Adreno (TM) 650)");
            ed.setStringValue(key, "Executable", "");
            ed.setStringValue(key, "Language", "English");
            ed.setDwordValue(key, "MultisampleMode", 0);
            ed.setDwordValue(key, "RefreshRate", 60);
            ed.setDwordValue(key, "ScreenHeight", 768);
            ed.setDwordValue(key, "ScreenWidth", 1024);
            ed.setDwordValue(key, "VideoModeSet", 1);
        }
    }

    /** Copia os arquivos do mod (assets/coc) para o jogo. O cocvr.ini do usuario nunca e sobrescrito. */
    private void syncMod(File game) throws IOException {
        File engine = new File(game, "Engine");
        File scripts = new File(engine, "scripts");
        scripts.mkdirs();
        for (String n : MOD_FILES) copyAssetIfDifferent("coc/" + n, new File(scripts, n));
        copyAssetIfDifferent("coc/dxvk.conf", new File(engine, "dxvk.conf"));
        File ini = new File(scripts, "cocvr.ini");
        if (!ini.exists()) copyAsset("coc/cocvr.ini", ini);
    }

    /** Sem os videos de abertura o Wine trava; granulado de filme desligado (incomoda no headset). */
    private void tweakGame(File game) {
        File vid = new File(game, "Development/pcvideo");
        if (vid.exists()) vid.renameTo(new File(game, "Development/pcvideo_off"));
        File marker = new File(game, "Engine/scripts/.cocvr-setup-v1");
        if (marker.exists()) return;
        File hd = new File(game, "Engine/scripts/CoCHD.ini");
        if (hd.isFile()) {
            String t = FileUtils.readString(hd);
            if (t != null) {
                String n = t.replaceAll("(?im)^(\\s*FilmGrain\\s*=\\s*)\\d+", "$10");
                if (!n.equals(t)) {
                    FileUtils.copy(hd, new File(game, "Engine/scripts/CoCHD.ini.antes-do-quest"));
                    FileUtils.writeString(hd, n);
                }
            }
        }
        FileUtils.writeString(marker, "1");
    }

    private void copyAssetIfDifferent(String asset, File dst) throws IOException {
        long size;
        try (InputStream in = getAssets().open(asset)) { size = streamLength(in); }
        if (dst.isFile() && dst.length() == size) {
            // mesmo tamanho: confere o conteudo
            try (InputStream a = getAssets().open(asset); InputStream b = new java.io.FileInputStream(dst)) {
                if (sameContent(a, b)) return;
            }
        }
        copyAsset(asset, dst);
    }

    private void copyAsset(String asset, File dst) throws IOException {
        File tmp = new File(dst.getPath() + ".tmp");
        try (InputStream in = getAssets().open(asset); OutputStream out = new FileOutputStream(tmp)) {
            byte[] buf = new byte[65536];
            int n;
            while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
        }
        dst.delete();
        if (!tmp.renameTo(dst)) throw new IOException("nao consegui gravar " + dst);
    }

    private static long streamLength(InputStream in) throws IOException {
        long total = 0; byte[] buf = new byte[65536]; int n;
        while ((n = in.read(buf)) > 0) total += n;
        return total;
    }

    private static boolean sameContent(InputStream a, InputStream b) throws IOException {
        byte[] x = new byte[65536], y = new byte[65536];
        while (true) {
            int n = a.read(x);
            if (n <= 0) return b.read() < 0;
            int got = 0;
            while (got < n) { int r = b.read(y, got, n - got); if (r <= 0) return false; got += r; }
            for (int i = 0; i < n; i++) if (x[i] != y[i]) return false;
        }
    }
}

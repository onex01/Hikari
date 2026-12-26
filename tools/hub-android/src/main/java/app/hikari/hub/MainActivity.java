package app.hikari.hub;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Intent;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.text.InputType;
import android.widget.Button;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.TextView;

import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.DatagramSocket;
import java.net.InetAddress;
import java.nio.charset.StandardCharsets;

public final class MainActivity extends Activity {
    private static final int EXPORT_CONFIG = 1;
    private static final int EXPORT_CERT = 2;
    private final Handler handler = new Handler(Looper.getMainLooper());
    private TextView status;
    private EditText host;
    private Button exportConfig;
    private Button exportCert;
    private final Runnable refresh = new Runnable() {
        @Override public void run() {
            if (!HubService.status.contentEquals(status.getText())) status.setText(HubService.status);
            exportConfig.setEnabled(new File(getFilesDir(), "home-hub.txt").isFile());
            exportCert.setEnabled(exportConfig.isEnabled());
            handler.postDelayed(this, 500);
        }
    };

    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        LinearLayout layout = new LinearLayout(this);
        layout.setOrientation(LinearLayout.VERTICAL);
        int inset = Math.round(24 * getResources().getDisplayMetrics().density);
        layout.setPadding(inset, inset, inset, inset);
        layout.setFitsSystemWindows(true);
        setContentView(layout);

        TextView title = new TextView(this);
        title.setText("Hikari Home Hub");
        title.setTextSize(24);
        layout.addView(title);
        status = new TextView(this);
        layout.addView(status);
        host = new EditText(this);
        host.setSingleLine();
        host.setInputType(InputType.TYPE_CLASS_PHONE);
        host.setHint("IPv4 в домашней сети");
        layout.addView(host);
        new Thread(() -> {
            String address = pairedAddress();
            runOnUiThread(() -> {
                if (!address.isEmpty() && host.getText().length() == 0) host.setText(address);
            });
        }, "Hikari network address").start();

        button(layout, "Запустить хаб", () -> {
            String address = host.getText().toString().trim();
            if (address.isEmpty()) {
                HubService.status = "Укажите IPv4 телефона в домашней сети";
                return;
            }
            if (Build.VERSION.SDK_INT >= 33 && checkSelfPermission(android.Manifest.permission.POST_NOTIFICATIONS) != 0) {
                requestPermissions(new String[]{android.Manifest.permission.POST_NOTIFICATIONS}, 3);
            }
            Intent start = new Intent(this, HubService.class).putExtra("host", address);
            if (Build.VERSION.SDK_INT >= 26) startForegroundService(start);
            else startService(start);
        });
        button(layout, "Остановить хаб", () -> {
            if (!HubService.status.equals("Хаб остановлен")) {
                startService(new Intent(this, HubService.class).setAction("stop"));
            }
        });
        TextView instructions = new TextView(this);
        instructions.setText("Сохраните оба файла и скопируйте их в config/ рядом с EBOOT.PBP на PSP.");
        layout.addView(instructions);
        exportConfig = button(layout, "Сохранить home-hub.txt", () -> export(EXPORT_CONFIG, "home-hub.txt"));
        exportCert = button(layout, "Сохранить home-hub.pem", () -> export(EXPORT_CERT, "home-hub.pem"));
        button(layout, "Данные для настройки PSP", this::showPairing);
    }

    private String readPairingFile(String name) throws IOException {
        try (InputStream input = new FileInputStream(new File(getFilesDir(), name))) {
            byte[] bytes = new byte[96];
            int length = input.read(bytes);
            if (length <= 0) throw new IOException();
            return new String(bytes, 0, length, StandardCharsets.US_ASCII).trim();
        }
    }

    private void showPairing() {
        String message = "Сначала запустите хаб.";
        try {
            String[] config = readPairingFile("home-hub.txt").split(" ");
            String fingerprint = readPairingFile("fingerprint.txt");
            if (config.length == 2) message = "IPv4: " + config[0] + "\n\nКлюч:\n" + config[1] + "\n\nSHA-256:\n" + fingerprint;
        } catch (IOException ignored) { }
        new AlertDialog.Builder(this).setTitle("Настройки PSP → Домашние хабы")
                .setMessage(message).setPositiveButton("OK", null).show();
    }

    private String pairedAddress() {
        try (InputStream input = new FileInputStream(new File(getFilesDir(), "home-hub.txt"))) {
            byte[] bytes = new byte[96];
            int length = input.read(bytes);
            if (length > 0) return new String(bytes, 0, length, StandardCharsets.US_ASCII).split(" ")[0];
        } catch (IOException ignored) { }
        try (DatagramSocket socket = new DatagramSocket()) {
            socket.connect(InetAddress.getByAddress(new byte[]{1, 1, 1, 1}), 53);
            return socket.getLocalAddress().getHostAddress();
        } catch (IOException ignored) {
            return "";
        }
    }

    private Button button(LinearLayout layout, String text, Runnable action) {
        Button button = new Button(this);
        button.setText(text);
        button.setOnClickListener(view -> action.run());
        layout.addView(button);
        return button;
    }

    private void export(int request, String name) {
        startActivityForResult(new Intent(Intent.ACTION_CREATE_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE)
                .setType("application/octet-stream").putExtra(Intent.EXTRA_TITLE, name), request);
    }

    @Override protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        if (result != RESULT_OK || data == null || data.getData() == null ||
                (request != EXPORT_CONFIG && request != EXPORT_CERT)) return;
        String name = request == EXPORT_CONFIG ? "home-hub.txt" : "home-hub.pem";
        try (InputStream input = new FileInputStream(new File(getFilesDir(), name));
             OutputStream output = getContentResolver().openOutputStream(data.getData())) {
            byte[] buffer = new byte[4096];
            int length;
            if (output == null) throw new IOException();
            while ((length = input.read(buffer)) >= 0) output.write(buffer, 0, length);
        } catch (IOException error) {
            android.widget.Toast.makeText(this, "Не удалось сохранить " + name, android.widget.Toast.LENGTH_LONG).show();
        }
    }

    @Override protected void onStart() { super.onStart(); handler.post(refresh); }
    @Override protected void onStop() { handler.removeCallbacks(refresh); super.onStop(); }
}

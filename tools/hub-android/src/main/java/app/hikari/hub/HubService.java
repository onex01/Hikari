package app.hikari.hub;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Intent;
import android.os.Build;
import android.os.IBinder;

import com.arthenica.ffmpegkit.FFmpegKit;
import com.arthenica.ffmpegkit.FFmpegKitConfig;
import com.arthenica.ffmpegkit.FFmpegSession;
import com.arthenica.ffmpegkit.Level;
import com.arthenica.ffmpegkit.LogRedirectionStrategy;
import com.arthenica.ffmpegkit.ReturnCode;
import com.chaquo.python.PyObject;
import com.chaquo.python.Python;
import com.chaquo.python.android.AndroidPlatform;

import java.util.concurrent.CountDownLatch;

public final class HubService extends Service {
    private static final String CHANNEL = "hikari-hub";
    private static final int NOTIFICATION = 1;
    static volatile String status = "Хаб остановлен";
    private volatile boolean stopping;
    private Thread worker;

    @Override public int onStartCommand(Intent intent, int flags, int startId) {
        if (intent == null) return START_NOT_STICKY;
        if ("stop".equals(intent.getAction())) {
            stopping = true;
            if (worker == null) stopSelf(startId);
            return START_NOT_STICKY;
        }
        if (worker != null) return START_NOT_STICKY;
        String host = intent.getStringExtra("host");
        status = "Запуск хаба…";
        startForeground(NOTIFICATION, notification(host));
        worker = new Thread(() -> {
            try {
                if (!Python.isStarted()) Python.start(new AndroidPlatform(this));
                FFmpegKitConfig.setLogLevel(Level.AV_LOG_INFO);
                FFmpegKitConfig.setLogRedirectionStrategy(LogRedirectionStrategy.NEVER_PRINT_LOGS);
                status = "Хаб: " + host + ":8443";
                Python.getInstance().getModule("android_hub").callAttr("run", getFilesDir().getPath(), host, this);
                status = "Хаб остановлен";
            } catch (RuntimeException | LinkageError error) {
                status = "Хаб не запустился: " + error.getMessage();
            } finally {
                stopForeground(STOP_FOREGROUND_REMOVE);
                stopSelf();
            }
        }, "Hikari home hub");
        worker.start();
        return START_NOT_STICKY;
    }

    public boolean shouldStop() { return stopping; }

    public boolean encode(String[] args, PyObject shouldStop, PyObject metadata) throws InterruptedException {
        CountDownLatch done = new CountDownLatch(1);
        FFmpegSession session = FFmpegKit.executeWithArgumentsAsync(args, result -> done.countDown(),
                log -> metadata.call(log.getMessage()), null);
        try {
            while (done.getCount() != 0) {
                if (shouldStop.call().toBoolean()) {
                    FFmpegKit.cancel(session.getSessionId());
                    return false;
                }
            }
            return ReturnCode.isSuccess(session.getReturnCode());
        } finally {
            if (done.getCount() != 0) FFmpegKit.cancel(session.getSessionId());
            done.await();
        }
    }

    private Notification notification(String host) {
        Notification.Builder builder;
        if (Build.VERSION.SDK_INT >= 26) {
            getSystemService(NotificationManager.class).createNotificationChannel(
                    new NotificationChannel(CHANNEL, "Hikari Home Hub", NotificationManager.IMPORTANCE_LOW));
            builder = new Notification.Builder(this, CHANNEL);
        } else {
            builder = new Notification.Builder(this);
        }
        PendingIntent open = PendingIntent.getActivity(this, 0, new Intent(this, MainActivity.class), PendingIntent.FLAG_IMMUTABLE);
        PendingIntent stop = PendingIntent.getService(this, 1, new Intent(this, HubService.class).setAction("stop"),
                PendingIntent.FLAG_IMMUTABLE);
        return builder.setSmallIcon(android.R.drawable.stat_sys_upload)
                .setContentTitle("Hikari Home Hub").setContentText(host + ":8443")
                .setContentIntent(open).setOngoing(true).addAction(android.R.drawable.ic_menu_close_clear_cancel, "Стоп", stop)
                .build();
    }

    @Override public void onTimeout(int startId, int foregroundServiceType) {
        stopping = true;
        stopSelf();
    }

    @Override public void onDestroy() {
        stopping = true;
        super.onDestroy();
    }

    @Override public IBinder onBind(Intent intent) { return null; }
}

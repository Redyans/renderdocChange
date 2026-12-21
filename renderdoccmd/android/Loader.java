package @RENDERDOC_ANDROID_PACKAGE_NAME@;
import android.os.Build;
import android.content.ActivityNotFoundException;
import android.net.Uri;
import android.util.Log;
import android.view.WindowManager;
import android.os.Environment;
import android.content.Intent;

public class Loader extends android.app.NativeActivity
{
    /* load our native library */
    static {
        System.loadLibrary("renderdoccmd"); // this will load VkLayer_GLES_RenderDoc as well
    }

    @Override
    protected void onCreate(android.os.Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);

        // if we're running on something older than Android M (6.0), return now
        // before requesting permissions as it's not supported
        if(Build.VERSION.SDK_INT < Build.VERSION_CODES.M)
            return;

        if (Build.VERSION.SDK_INT < 30 /*Build.VERSION_CODES.R*/) {
            // Permission callbacks and NativeActivity lifecycle events run on this thread.
            // Waiting here prevents Android from delivering the result and causes an ANR.
            String permission = android.Manifest.permission.WRITE_EXTERNAL_STORAGE;
            if (checkSelfPermission(permission) != android.content.pm.PackageManager.PERMISSION_GRANTED)
                requestPermissions(new String[] { permission }, 1);
        }
        else {
            try {
                java.lang.reflect.Method method = Environment.class.getMethod("isExternalStorageManager");

                Boolean result = (Boolean)method.invoke(null);

                // Only request access for this ABI's helper. Some OEMs only provide the list.
                if (!result) {
                    try {
                        startActivity(new Intent("android.settings.MANAGE_APP_ALL_FILES_ACCESS_PERMISSION",
                                                 Uri.parse("package:" + getPackageName())));
                    } catch (ActivityNotFoundException e) {
                        startActivity(new Intent("android.settings.MANAGE_ALL_FILES_ACCESS_PERMISSION"));
                    }
                }
            } catch (Exception e) {
                Log.w("renderdoccmd", "Unable to open the storage permission settings", e);
            }
        }
    }
}

package org.pib;

import android.os.IBinder;
import android.os.Parcel;
import android.os.Process;
import java.lang.reflect.Method;

/**
 * Fixed pvrtracking Binder client invoked by pib_companion via app_process.
 * Verified on PICO OS 5.13.7 SELinux Enforcing:
 *   - tx 8:  query("hand-tracking-enable") -> 0 or 1
 *   - tx 20: start hand tracking (oneway)
 *   - tx 21: stop hand tracking (oneway)
 */
public final class TrackingControl {
    private static final String SERVICE = "pvrtracking";
    private static final String DESCRIPTOR = "pvr.ITrackingService";

    public static String execute(String op) throws Exception {
        if (Process.myUid() != 0) {
            throw new IllegalStateException("root required");
        }
        if (!"query".equals(op) && !"start".equals(op) && !"stop".equals(op)) {
            throw new IllegalStateException("unsupported operation: " + op);
        }
        Parcel in = Parcel.obtain();
        Parcel out = Parcel.obtain();
        try {
            Class<?> sm = Class.forName("android.os.ServiceManager");
            Method check = sm.getDeclaredMethod("checkService", String.class);
            IBinder binder = (IBinder) check.invoke(null, SERVICE);
            if (binder == null || !DESCRIPTOR.equals(binder.getInterfaceDescriptor())) {
                throw new IllegalStateException("pvrtracking unavailable");
            }
            in.writeInterfaceToken(DESCRIPTOR);
            if ("query".equals(op)) {
                in.writeInt(5);
                in.writeString("hand-tracking-enable");
                if (!binder.transact(8, in, out, 0)) {
                    throw new IllegalStateException("query rejected");
                }
                out.readException();
                int value = out.readInt();
                return "tracking_config=" + value;
            } else {
                int code = "start".equals(op) ? 20 : 21;
                if (!binder.transact(code, in, null, IBinder.FLAG_ONEWAY)) {
                    throw new IllegalStateException("tx " + code + " rejected");
                }
                return "ok";
            }
        } finally {
            in.recycle();
            out.recycle();
        }
    }

    public static void main(String[] args) {
        if (args.length != 1) {
            System.err.println("usage: query|start|stop");
            System.exit(2);
        }
        try {
            System.out.println(execute(args[0]));
        } catch (Exception e) {
            System.err.println("err: " + e.getMessage());
            System.exit(1);
        }
    }
}

// SPDX-License-Identifier: GPL-3.0-only
package dev.kreijstal.aosppocket.runtime;

import android.content.Context;
import android.graphics.*;
import android.net.*;
import android.os.*;
import android.view.MotionEvent;
import java.io.*;
import java.util.Set;
import java.util.concurrent.*;
import dev.kreijstal.aosppocket.bridge.DisplayGeometry;
import dev.kreijstal.aosppocket.bridge.AnonymousFrames;
import android.view.Surface;

/** Persistent direct Android session owned by GuestService, independent of windows. */
final class DirectSession implements AutoCloseable {
    interface Listener {
        void status(String message);
        void ready();
        void stopped(String message);
        /** The guest cannot continue and should be stopped and started again. */
        default void restart(String reason){}
    }
    private final Context context;
    private final Listener listener;
    private final DisplayGeometry geometry;
    private final Handler main=new Handler(Looper.getMainLooper());
    private final Set<LocalSocket> sockets=ConcurrentHashMap.newKeySet();
    private final ThreadPoolExecutor commands=new ThreadPoolExecutor(1,1,0,TimeUnit.SECONDS,new ArrayBlockingQueue<>(128));
    // APK copies and PackageInstaller callbacks can take minutes. Input must
    // keep its ordered socket and worker while those operations are pending.
    private final ThreadPoolExecutor operations=new ThreadPoolExecutor(1,1,0,TimeUnit.SECONDS,new ArrayBlockingQueue<>(8));
    private final Thread worker;
    private volatile boolean closed,visible,ready;
    private volatile java.lang.Process init;
    private BootBattery battery;
    private HostBroker hostBroker;
    private GuestPower power;
    private CeStorage ceStorage;
    private RuntimeLog runtimeLog;
    private HostAudio audio32;
    private ExternalVolume32 external32;
    private GuestLog32 log32;
    private volatile GuestInput32 input32;
    private final String runId=java.util.UUID.randomUUID().toString().replace("-","");
    private volatile String cleanupFailure;
    private File root;
    private Connection input;
    private final Object frameLock=new Object(), visibilityLock=new Object();
    private volatile Surface surface;
    private long surfaceGeneration;
    private AnonymousFrames sharedFrames;
    private int front=-1;
    void surface(Surface value) {synchronized(frameLock){surface=value;surfaceGeneration++;}wakeDisplay();}
    void detach(Surface value) {synchronized(frameLock){if(surface==value){surface=null;surfaceGeneration++;}}wakeDisplay();}
    private void wakeDisplay(){synchronized(visibilityLock){visibilityLock.notifyAll();}}
    Bitmap snapshot() {
        synchronized(frameLock) {
            if(sharedFrames==null || front<0)return null;
            Bitmap bitmap=Bitmap.createBitmap(geometry.width,geometry.height,Bitmap.Config.ARGB_8888);
            bitmap.copyPixelsFromBuffer(sharedFrames.slot(front));return bitmap;
        }
    }
    private final int refreshHz;
    private final int sdk;
    private final String androidName;
    DirectSession(Context context,DisplayGeometry geometry,int refreshHz,Listener listener) {
        this(context,geometry,refreshHz,28,listener);
    }
    DirectSession(Context context,DisplayGeometry geometry,int refreshHz,int sdk,Listener listener) {
        this.context=context;this.geometry=geometry;this.refreshHz=refreshHz;this.sdk=sdk;this.androidName="Android "+(sdk==32?"12L":sdk==29?"10":"9");
        this.listener=listener;worker=new Thread(this::run,"PocketAndroid"+sdk);
    }
    void start(){worker.start();}
    boolean running(){return init!=null && init.isAlive() && !closed;}
    void visible(boolean value){visible=value;wakeDisplay();}
    private void status(String text){main.post(()->{if(!closed)listener.status(text);});}
    private void run() {
        String ended=androidName+" stopped. Tap Start to boot again.";
        try {
            // A previous app process may have been killed while Android 9 was up.
            root=DirectImage.root(context,sdk);
            int leftover=DirectImage.stopLeftovers(root);
            if(leftover>0) {
                android.util.Log.w("PocketRuntime","Stopped "+leftover+" "+androidName+" process(es) left by an earlier app process");
                status("Stopped "+androidName+" left running by an earlier app process.");
            }
            CeMigration.finishVerified(root);
            final int[] percent={-1};
            root=DirectImage.prepare(context,geometry,refreshHz,sdk,new GuestImage.Progress(){
                private String phase="Setting up "+androidName;
                @Override public void phase(String value){phase=value;percent[0]=-1;status(value+"…");}
                @Override public void update(long done,long total){
                    int value=total==0?0:(int)(100*done/total);
                    if(value!=percent[0]){percent[0]=value;status(phase+": "+value+"%");}
                }
            });
            synchronized(this) {
                if(closed)return;
                java.nio.file.Files.deleteIfExists(new File(root,"logs/display-performance.json").toPath());
                battery=new BootBattery(context,root);hostBroker=new HostBroker(context,root);
                ceStorage=new CeStorage(root,()->main.post(()->{if(!closed)listener.restart("Encrypted storage stopped working; restarting Android…");}));
                if(sdk==29 || sdk==32)power=new GuestPower(context,root);
                if(sdk==32){audio32=new HostAudio(root,context);log32=new GuestLog32(root);if(ExternalVolume32.gate(root) && !ExternalVolume32.selected(root))android.util.Log.i("PocketStorage","External storage volume disabled: it needs host AppFuse (touch /"+ExternalVolume32.ALLOW+" to allow)");if(ExternalVolume32.selected(root))external32=new ExternalVolume32(root);}
                init=DirectImage.start(root,runId);
                runtimeLog=new RuntimeLog(new File(root,"logs/manager-init.log"));
            }
            status(androidName+" starting…");
            long deadline=SystemClock.elapsedRealtime()+240000;
            Connection frames=null;
            while(!closed && init.isAlive() && SystemClock.elapsedRealtime()<deadline) {
                try {
                    if(sdk==32) {
                        File marker=new File(root,"tmp/pocket-runtime-ready");
                        if(!marker.isFile() || !new String(java.nio.file.Files.readAllBytes(marker.toPath()),"UTF-8").trim().equals(runId)) {
                            Thread.sleep(300);continue;
                        }
                        GuestInput32 candidate=new GuestInput32(root,geometry.width,geometry.height);
                        try{candidate.prepare();}catch(IOException error){candidate.close();throw error;}
                        input32=candidate;
                    }else frames=new Connection();
                    break;
                }
                catch(IOException notReady){Thread.sleep(300);}
            }
            if(sdk==32?input32==null:frames==null)throw new IOException(androidName+" did not open its display/input endpoint; see "+root.getName()+"/logs/manager-init.log");
            AnonymousFrames shared=AnonymousFrames.create(geometry);
            long presenter=Native.createFramePresenter();
            try(Connection control=frames;ComposerConnection channel=new ComposerConnection(shared)) {
                synchronized(frameLock){sharedFrames=shared;front=-1;}
                ready=true;main.post(()->{if(!closed)listener.ready();});
                long sequence=0,renderedGeneration=-1;FrameReport report=new FrameReport(presenter,channel.fps,shared.frameBytes);
                int release=-1;boolean active=false;
                while(!closed && init.isAlive()) {
                    synchronized(visibilityLock) {
                        if(!visible || surface==null || !surface.isValid()) {
                            if(active){channel.command(3);active=false;}
                            while(!closed && init.isAlive() && (!visible || surface==null || !surface.isValid()))visibilityLock.wait(1000);
                        }
                    }
                    if(closed || !init.isAlive())break;
                    if(!active){channel.command(1);active=true;report.resume();}
                    synchronized(frameLock) {
                        Surface target=surface;
                        if(front>=0 && surfaceGeneration!=renderedGeneration && target!=null && target.isValid()) {
                            long began=SystemClock.elapsedRealtimeNanos();
                            boolean shown=Native.presentFrame(presenter,target,shared.slot(front),geometry.width,geometry.height);
                            if(shown)renderedGeneration=surfaceGeneration;
                            report.redraw(SystemClock.elapsedRealtimeNanos()-began,shown);
                        }
                    }
                    channel.out.writeInt(2);channel.out.writeLong(sequence);channel.out.writeInt(release);channel.out.flush();release=-1;
                    long actual=channel.in.readLong();
                    if(actual==0){report.sample();continue;} // Idle output has no screenshot or pixel copy.
                    int slot=channel.in.readInt();long capture=channel.in.readLong();
                    if(actual<=sequence || slot<0 || slot>=dev.kreijstal.aosppocket.bridge.SharedFrames.SLOT_COUNT || capture<0)
                        throw new IOException("Invalid composer buffer ownership");
                    sequence=actual;
                    long presentBegan=SystemClock.elapsedRealtimeNanos();boolean presented=false;
                    synchronized(frameLock) {
                        release=front;front=slot;
                        Surface target=surface;
                        if(!closed && visible && target!=null && target.isValid())
                            presented=Native.presentFrame(presenter,target,shared.slot(slot),geometry.width,geometry.height);
                        renderedGeneration=presented?surfaceGeneration:-1;
                    }
                    report.record(sequence,capture,SystemClock.elapsedRealtimeNanos()-presentBegan,presented);
                    report.sample();
                }
            } finally {
                synchronized(frameLock){sharedFrames=null;front=-1;shared.close();}
                Native.destroyFramePresenter(presenter);
            }

            if(!closed)ended=androidName+" exited with code "+init.exitValue()+". See "+root.getName()+"/logs/manager-init.log.";
        } catch(InterruptedException cancelled){Thread.currentThread().interrupt();}
        catch(Exception error){if(!closed)ended=androidName+" failed: "+error.getMessage();}
        finally {
            boolean cleanupInterrupted=Thread.interrupted();
            closed=true;ready=false;commands.shutdownNow();operations.shutdownNow();
            for(LocalSocket socket:sockets)try{socket.close();}catch(IOException ignored){}
            if(external32!=null)try{external32.close();}catch(Exception error){cleanupFailure="External storage cleanup failed: "+error;}
            java.lang.Process current=init;
            if(current!=null) {
                if(sdk==32 && current.isAlive())try {
                    java.lang.Process stop=DirectImage.admin(root,"/",java.util.Arrays.asList("/system/bin/pocket-setprop-api32","pocket.control.stop","1"));
                    try{if(!stop.waitFor(3,TimeUnit.SECONDS) || stop.exitValue()!=0)cleanupFailure="Guest supervisor rejected stop";}
                    finally{if(stop.isAlive())stop.destroyForcibly();}
                }catch(Exception error){cleanupFailure="Guest stop failed: "+error;}
                if(sdk!=32)current.destroy();
                try {if(!current.waitFor(8,TimeUnit.SECONDS)){cleanupFailure="Guest supervisor required forced termination";current.destroyForcibly();current.waitFor(2,TimeUnit.SECONDS);}}
                catch(InterruptedException interrupted){current.destroyForcibly();}
            }
            if(input32!=null)input32.close();
            if(sdk==32 && root!=null)try {
                if(DirectImage.stopLeftovers(root)>0)cleanupFailure="Guest supervisor left processes requiring cleanup";
            }catch(Exception error){cleanupFailure="Guest process cleanup failed: "+error;}
            if(battery!=null)battery.close();
            if(hostBroker!=null)hostBroker.close();
            if(power!=null)power.close();
            if(audio32!=null)audio32.close();
            if(log32!=null)try {
                log32.close();java.nio.file.Files.write(new File(root,"logs/native.log").toPath(),log32.text().getBytes("UTF-8"));
            }catch(Exception error){cleanupFailure="Guest log cleanup failed: "+error;}
            if(ceStorage!=null) {
                byte[] migration=ceStorage.takePreparedSecret();
                try {
                    DirectImage.stopLeftovers(root);
                    String exported=null;
                    if(migration==null && CePlainExport.requested(root)) {
                        main.post(()->listener.status("Decrypting "+androidName+" private storage…"));
                        try{exported=CePlainExport.perform(root,ceStorage.exportSource());ceStorage.enrollEmulated();}
                        catch(dev.kreijstal.aosppocket.storage.CeNamespace.FsException locked){if(locked.errno!=13)throw locked;}
                    }
                    ceStorage.close();
                    if(CePlainExport.requested(root)) {
                        if(exported==null)ended=androidName+" storage is still encrypted: unlock Android before stopping it to decrypt.";
                        else {
                            CePlainExport.finish(root);
                            android.util.Log.i("PocketCE","Exported encrypted storage to plain storage: "+exported);
                            ended=androidName+" storage decrypted ("+exported+"). Start the guest.";
                        }
                    }
                    if(migration!=null) {
                        main.post(()->listener.status("Encrypting "+androidName+" private storage…"));
                        CeMigration.perform(root,migration);
                        ended=androidName+" storage encrypted. Start the guest and unlock with its existing password.";
                    }
                }catch(Exception error){ended=androidName+" storage operation failed: "+error.getMessage();}
                finally{if(migration!=null)java.util.Arrays.fill(migration,(byte)0);}
            }
            if(runtimeLog!=null)runtimeLog.close();
            // Keep the reason the session ended; the cleanup failure alone hides it.
            if(cleanupFailure!=null)ended=androidName+" cleanup failed: "+cleanupFailure+" (session end: "+ended+")";
            final String message=ended;main.post(()->listener.stopped(message));
            if(cleanupInterrupted)Thread.currentThread().interrupt();
        }
    }
    private final class Connection implements AutoCloseable {
        final LocalSocket socket=new LocalSocket();
        final DataInputStream in;
        final DataOutputStream out;
        Connection() throws IOException {
            sockets.add(socket);
            try {
                if(closed)throw new IOException("Session closed");
                socket.connect(new LocalSocketAddress(new File(root,"dev/socket/pocket_control").getPath(),LocalSocketAddress.Namespace.FILESYSTEM));
                socket.setSoTimeout(15000);
                in=new DataInputStream(new BufferedInputStream(socket.getInputStream()));
                out=new DataOutputStream(new BufferedOutputStream(socket.getOutputStream()));
                DisplayGeometry actual=DisplayGeometry.read(in);
                if(!geometry.equals(actual))throw new IOException("Guest display "+actual+" does not match host "+geometry);
            } catch(IOException error){close();throw error;}
        }
        @Override public void close(){sockets.remove(socket);try{socket.close();}catch(IOException ignored){}}
    }
    private final class FrameReport {
        final long presenter;final int fps,bytes;
        final String guestEgl;
        long sequence,received,presented,attempts,intervalFrames,captureTotal,presentTotal,maxCapture;
        long measuredAt=SystemClock.elapsedRealtimeNanos();
        FrameReport(long presenter,int fps,int bytes){
            this.presenter=presenter;this.fps=fps;this.bytes=bytes;
            String egl=sdk==32?"unknown":"swiftshader";
            if(sdk==32)try(BufferedReader reader=new BufferedReader(new FileReader(new File(root,"system/etc/pocket-profile.prop")))){
                String line;
                while((line=reader.readLine())!=null)
                    if(line.startsWith("ro.hardware.egl="))egl=line.substring("ro.hardware.egl=".length());
            }catch(IOException ignored){}
            guestEgl=egl;
        }
        void resume(){measuredAt=SystemClock.elapsedRealtimeNanos();intervalFrames=0;}
        void record(long version,long copy,long duration,boolean shown) {
            sequence=version;received++;captureTotal+=copy;maxCapture=Math.max(maxCapture,copy);redraw(duration,shown);
        }
        void redraw(long duration,boolean shown){attempts++;presentTotal+=duration;if(shown){presented++;intervalFrames++;}}
        void sample()throws Exception {
            long now=SystemClock.elapsedRealtimeNanos(),elapsed=now-measuredAt;
            if(received==0 || elapsed<2000000000L)return;
            String[] gpu=Native.framePresenterInfo(presenter);
            org.json.JSONObject result=new org.json.JSONObject()
                .put("transport","composer-rgba").put("backing","anonymous").put("codec","none")
                .put("pixel_bytes_over_socket",0).put("target_fps",fps).put("screenshot_calls",0)
                .put("presenter",gpu[0]).put("host_gl_renderer",gpu[1]).put("host_gl_vendor",gpu[2]).put("gpu_fallback_reason",gpu[3])
                .put("guest_egl",guestEgl)
                .put("gpu_buffers",gpu[0].equals("ahardwarebuffer-egl")?2:0)
                .put("width",geometry.width).put("height",geometry.height)
                .put("shared_bytes",(long)dev.kreijstal.aosppocket.bridge.SharedFrames.SLOT_COUNT*bytes)
                .put("frames_presented",presented).put("frames_received",received).put("composer_sequence",sequence)
                .put("interval_fps",intervalFrames*1000000000.0/elapsed)
                .put("mean_capture_ms",captureTotal/received/1000000.0).put("mean_copy_ms",captureTotal/received/1000000.0)
                .put("max_capture_ms",maxCapture/1000000.0).put("mean_present_ms",presentTotal/Math.max(1,attempts)/1000000.0);
            java.nio.file.Files.write(new File(root,"logs/display-performance.json").toPath(),result.toString().getBytes("UTF-8"));
            android.util.Log.i("PocketFrames",result.toString());measuredAt=now;intervalFrames=0;
        }
    }
    private final class ComposerConnection implements AutoCloseable {
        final LocalSocket socket=new LocalSocket();
        final DataInputStream in;
        final DataOutputStream out;
        final int fps;
        ComposerConnection(AnonymousFrames frames)throws IOException {
            sockets.add(socket);
            try {
                if(closed)throw new IOException("Session closed");
                socket.connect(new LocalSocketAddress(new File(root,"dev/socket/pocket_composer").getPath(),LocalSocketAddress.Namespace.FILESYSTEM));
                socket.setSoTimeout(15000);
                in=new DataInputStream(new BufferedInputStream(socket.getInputStream()));
                out=new DataOutputStream(new BufferedOutputStream(socket.getOutputStream()));
                if(in.readInt()!=0x504b4331 || in.readInt()!=geometry.width || in.readInt()!=geometry.height)
                    throw new IOException("Composer geometry does not match the guest");
                fps=in.readInt();if(fps<1 || fps>120)throw new IOException("Invalid composer refresh rate");
                socket.setFileDescriptorsForSend(new FileDescriptor[]{frames.descriptor()});
                socket.getOutputStream().write(0);socket.setFileDescriptorsForSend(null);
                if(in.readInt()!=1)throw new IOException("Composer refused shared memory");
            }catch(IOException error){close();throw error;}
        }
        void command(int op)throws IOException {out.writeInt(op);out.flush();if(in.readInt()!=1)throw new IOException("Composer control failed");}
        @Override public void close(){sockets.remove(socket);try{socket.close();}catch(IOException ignored){}}
    }
    private interface Command {void run(Connection connection)throws Exception;}
    private void submit(Command command) {
        submit(command,false);
    }
    private void submit(Command command,boolean motion) {
        if(!ready || closed)return;
        try {InputCommandQueue.execute(commands,()->{
            try {if(input==null)input=new Connection();command.run(input);}
            catch(Exception error){if(input!=null)input.close();input=null;status(androidName+" control failed: "+error.getMessage());}
        },motion);}catch(RejectedExecutionException full){status("Guest input queue is busy; try again.");}
    }
    private void submitOperation(Command command) {
        if(!ready || closed)return;
        try {operations.execute(()->{
            // GuestControl serves each connection on its own thread. A second
            // socket is essential: sharing input's stream would still block it.
            try(Connection connection=new Connection()){command.run(connection);}
            catch(Exception error){
                String detail=error.getMessage();
                if(detail==null || detail.isEmpty())detail=error instanceof EOFException
                    ? "Guest closed the connection without returning a result."
                    : error.getClass().getSimpleName();
                String message=androidName+" operation failed: "+detail;
                android.util.Log.e("PocketOperations",message,error);
                status(message);
                main.post(()->android.widget.Toast.makeText(context,message,android.widget.Toast.LENGTH_LONG).show());
            }
        });}catch(RejectedExecutionException full){status("Guest operation queue is busy; try again.");}
    }
    void touch(MotionEvent event,float scaleX,float scaleY) {
        if(sdk==32){GuestInput32 target=input32;if(ready && !closed && target!=null)target.touch(event,scaleX,scaleY);return;}
        if(event.getPointerCount()>10)return;
        final int count=event.getPointerCount(),action=event.getAction();
        final long down=event.getDownTime(),time=event.getEventTime();
        final int[] ids=new int[count];final float[] x=new float[count],y=new float[count];
        for(int i=0;i<count;i++){ids[i]=event.getPointerId(i);x[i]=event.getX(i)*scaleX;y[i]=event.getY(i)*scaleY;}
        // Replace only consecutive, unsent MOVE samples. Pointer changes,
        // release/cancel and navigation remain ordered queue boundaries.
        submit(c->{c.out.writeInt(2);c.out.writeLong(down);c.out.writeLong(time);c.out.writeInt(action);c.out.writeInt(count);
            for(int i=0;i<count;i++){c.out.writeInt(ids[i]);c.out.writeFloat(x[i]);c.out.writeFloat(y[i]);}
            c.out.flush();if(!c.in.readBoolean())throw new IOException("Guest rejected touch input");},
            event.getActionMasked()==MotionEvent.ACTION_MOVE);
    }
    void key(int code){
        if(sdk==32) {
            GuestInput32 target=input32;if(!ready || closed || target==null)return;
            long now=SystemClock.uptimeMillis();
            for(int action:new int[]{android.view.KeyEvent.ACTION_DOWN,android.view.KeyEvent.ACTION_UP})
                target.key(new android.view.KeyEvent(now,SystemClock.uptimeMillis(),action,code,0));
            return;
        }
        submit(c->{c.out.writeInt(3);c.out.writeInt(code);c.out.flush();if(!c.in.readBoolean())throw new IOException("Guest rejected navigation");});
    }
    boolean fullKey(android.view.KeyEvent event){GuestInput32 target=input32;return sdk==32 && ready && !closed && target!=null && target.key(event);}
    void importHostContacts(){if(sdk==32){toolOperation(()->status(runTool("contacts")));return;}submitOperation(c->{c.socket.setSoTimeout(90000);c.out.writeInt(5);c.out.flush();status(c.in.readUTF());});}
    void checkHostBridges(){
        if(sdk==32){toolOperation(()->{String value=runTool("network");java.nio.file.Files.write(new File(root,"logs/host-bridge-check.json").toPath(),value.getBytes("UTF-8"));status(value);});return;}
        submitOperation(c->{
        c.socket.setSoTimeout(30000);
        try {
            c.out.writeInt(6);c.out.writeUTF("https://example.com/");c.out.flush();String result=c.in.readUTF();
            java.nio.file.Files.write(new File(root,"logs/host-bridge-check.json").toPath(),result.getBytes("UTF-8"));
            org.json.JSONObject report=new org.json.JSONObject(result);
            status("Guest network: "+(report.optBoolean("guest_network_connected")?"connected":"offline")+
                " · HTTPS "+(report.has("http_status")?report.optInt("http_status"):report.optString("http_error","unavailable")));
        } finally {c.socket.setSoTimeout(15000);}
    });}
    void checkHostDevices(){
        if(sdk==32){toolOperation(()->{String value=runTool("devices");java.nio.file.Files.write(new File(root,"logs/host-device-check.json").toPath(),value.getBytes("UTF-8"));status(value);});return;}
        submitOperation(c->{
        c.socket.setSoTimeout(60000);
        try {
            c.out.writeInt(7);c.out.flush();String result=c.in.readUTF();
            java.nio.file.Files.write(new File(root,"logs/host-device-check.json").toPath(),result.getBytes("UTF-8"));
            org.json.JSONObject report=new org.json.JSONObject(result);StringBuilder summary=new StringBuilder("Host checks:");
            for(String name:new String[]{"camera","audio","sensors","contacts","phone","location"})
                summary.append(' ').append(name).append('=').append(report.getJSONObject(name).getString("status"));
            status(summary.toString());
        } finally {c.socket.setSoTimeout(15000);}
    });}
    void openGuestDialer(){if(sdk==32){toolOperation(()->status(runTool("dialer")));return;}submitOperation(c->{c.out.writeInt(8);c.out.flush();if(!c.in.readBoolean())throw new IOException("Guest dialer did not open");});}
    private String appPreferences(){return sdk==32?"guest-last-app-api32":"guest-last-app";}
    boolean hasLastApp(){return !context.getSharedPreferences(appPreferences(),Context.MODE_PRIVATE).getString("package","").isEmpty();}
    void openLastApp(){
        if(sdk==32){toolOperation(()->status(runTool("open",context.getSharedPreferences(appPreferences(),Context.MODE_PRIVATE).getString("package",""))));return;}
        submitOperation(c->{
        String name=context.getSharedPreferences("guest-last-app",Context.MODE_PRIVATE).getString("package","");
        if(name.isEmpty())throw new IOException("Install a guest APK first");
        c.out.writeInt(9);c.out.writeUTF(name);c.out.flush();
        if(!c.in.readBoolean())throw new IOException("App did not open");
    });}
    /** Installs one package: {@code base.apk} plus any split APKs, keyed by their file name. */
    void install(java.util.Map<String,android.net.Uri> apks) {
        if(sdk==32){toolOperation(()->install32(apks));return;}
        submitOperation(c->{
            File staged=new File(root,"system-data/pocket-import");
            deleteTree(staged);staged.mkdirs();
            try {
                int index=0;
                for(java.util.Map.Entry<String,android.net.Uri> apk:apks.entrySet()) {
                    status("Copying "+apk.getKey()+" ("+(++index)+"/"+apks.size()+")…");
                    File target=new File(staged,apk.getKey());
                    try(InputStream in=context.getContentResolver().openInputStream(apk.getValue());OutputStream out=new FileOutputStream(target)) {
                        if(in==null)throw new IOException("Cannot open selected APK");
                        GuestImage.copy(in,out,2L*1024*1024*1024);
                    }
                }
                status("Installing APKs in "+androidName+"…");
                c.socket.setSoTimeout(90000);c.out.writeInt(4);c.out.flush();
                String result=c.in.readUTF();
                if(!result.startsWith("Installed "))throw new IOException(result);
                if(result.startsWith("Installed "))context.getSharedPreferences("guest-last-app",Context.MODE_PRIVATE)
                    .edit().putString("package",result.substring(10)).apply();
                status(result);
            } finally {deleteTree(staged);c.socket.setSoTimeout(15000);}
        });
    }
    private static void deleteTree(File file) {
        if(java.nio.file.Files.isSymbolicLink(file.toPath())){file.delete();return;}
        File[] children=file.listFiles();
        if(children!=null)for(File child:children)deleteTree(child);
        file.delete();
    }
    @Override public synchronized void close() {
        closed=true;ready=false;wakeDisplay();commands.shutdownNow();operations.shutdownNow();
        for(LocalSocket socket:sockets)try{socket.close();}catch(IOException ignored){}
        if(init!=null && sdk!=32)init.destroy();
        // Do not interrupt waitFor during supervised cleanup: init needs time
        // to stop and reap its services before a new session can start.
        if(init==null)worker.interrupt();
    }
    private interface ToolOperation {void run()throws Exception;}
    private void toolOperation(ToolOperation operation) {
        if(!ready || closed)return;
        try{operations.execute(()->{
            if(closed)return;
            try{operation.run();}
            catch(Exception error){if(!closed){status(androidName+" operation failed: "+error.getMessage());android.util.Log.e("PocketOperations","API32 operation failed",error);}}
        });}catch(RejectedExecutionException full){status("Guest operation queue is busy; try again.");}
    }
    private String runTool(String... arguments)throws Exception {
        File log=new File(root,"logs/manager-operation.log");
        if(GuestManager32.selected(root))return GuestManager32.execute(root,geometry.width,geometry.height,sockets,()->closed,log,arguments);
        java.util.List<String> command=new java.util.ArrayList<>();command.add("/system/bin/pocket-manager-api32");command.addAll(java.util.Arrays.asList(arguments));
        ProcessBuilder builder=new ProcessBuilder(SyscallBackend.command(root,"/",command)).directory(root);
        builder.environment().clear();builder.environment().putAll(SyscallBackend.environment(root,android.os.Process.myPid(),32));
        builder.redirectErrorStream(true).redirectOutput(log);
        java.lang.Process process=builder.start();
        try {
            if(!process.waitFor(150,TimeUnit.SECONDS))throw new IOException("Guest operation timed out");
            if(log.length()>2*1024*1024)throw new IOException("Guest operation log exceeds size limit");
            String output=new String(java.nio.file.Files.readAllBytes(log.toPath()),"UTF-8");
            if(process.exitValue()!=0)throw new IOException(output.length()>1000?output.substring(output.length()-1000):output);
            for(String line:output.split("\n"))if(line.startsWith("POCKET_MANAGER32_RESULT "))return line.substring("POCKET_MANAGER32_RESULT ".length());
            throw new IOException("Guest operation returned no result");
        }finally{if(process.isAlive())process.destroyForcibly();}
    }
    private void install32(java.util.Map<String,android.net.Uri> apks)throws Exception {
        if(apks.isEmpty() || apks.size()>128 || !apks.containsKey("base.apk"))throw new IOException("Select base.apk and its matching splits");
        File staged=new File(root,"system-data/pocket-import");deleteTree(staged);
        if(!staged.mkdirs())throw new IOException("Cannot create import directory");
        try {
            for(java.util.Map.Entry<String,android.net.Uri> apk:apks.entrySet()) {
                if(!apk.getKey().matches("[a-zA-Z0-9_.-]+\\.apk"))throw new IOException("Invalid APK filename");
                status("Copying "+apk.getKey()+"…");
                try(InputStream in=context.getContentResolver().openInputStream(apk.getValue());OutputStream out=new FileOutputStream(new File(staged,apk.getKey()))) {
                    if(in==null)throw new IOException("Cannot open selected APK");GuestImage.copy(in,out,2L*1024*1024*1024);
                }
            }
            status("Installing APKs in Android 12L…");String result=runTool("install");
            if(!result.startsWith("Installed "))throw new IOException(result);
            context.getSharedPreferences(appPreferences(),Context.MODE_PRIVATE).edit().putString("package",result.substring(10)).apply();status(result);
        }finally{deleteTree(staged);}
    }
    org.json.JSONObject report(boolean nativeLogs)throws Exception {
        org.json.JSONObject result=new org.json.JSONObject().put("sdk",sdk).put("runId",runId).put("ready",ready)
            .put("running",running()).put("closed",closed).put("cleanupFailure",cleanupFailure);
        if(input32!=null)result.put("input",input32.report());
        if(audio32!=null)result.put("audio",audio32.report());
        if(external32!=null)result.put("externalStorage",external32.report());
        if(init!=null){boolean alive=init.isAlive();result.put("ownerAlive",alive);if(!alive)result.put("ownerExitCode",init.exitValue());}
        if(nativeLogs && log32!=null)result.put("nativeLog",log32.text());
        return result;
    }
}

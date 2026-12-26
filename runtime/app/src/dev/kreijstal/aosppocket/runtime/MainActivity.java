// SPDX-License-Identifier: GPL-3.0-only
package dev.kreijstal.aosppocket.runtime;

import android.app.ActivityManager;
import android.content.*;
import android.graphics.Color;
import android.os.Bundle;
import android.view.*;
import android.widget.*;
import dev.kreijstal.aosppocket.bridge.DisplayGeometry;

/** Display page: the guest card and page navigation, with management on Settings. */
public final class MainActivity extends RuntimeActivity {
    private ScreenCard card;
    private LinearLayout idle;
    private LinearLayout quickBar;
    private Button start, clipToGuest, clipFromGuest, filesButton;
    @Override public void onCreate(Bundle state) {
        setTheme(android.R.style.Theme_Material_Light_NoActionBar);
        super.onCreate(state);
        syncClipboardOnFocus = true;
        autoStart=getIntent().getBooleanExtra("start_guest",false);
        setTaskDescription(new ActivityManager.TaskDescription("Pocket Manager",null,0xff16746e));
        LinearLayout layout=new LinearLayout(this); layout.setOrientation(LinearLayout.VERTICAL);
        FrameLayout page=new FrameLayout(this); page.setBackgroundColor(0xffeef1f4);
        page.setContentDescription("Android page"); page.setPadding(dp(8),dp(8),dp(8),dp(8));
        card=new ScreenCard(); card.setContentDescription("Android screen card");
        display=new GuestDisplay(this,false,true);
        card.addView(display,new FrameLayout.LayoutParams(-1,-1));
        Button expand=new Button(this); expand.setText("⛶"); expand.setTextSize(23); expand.setPadding(0,0,0,0);
        expand.setContentDescription("Full screen"); expand.setOnClickListener(v->startActivity(GuestActivity.intent(this)));
        card.addView(expand,new FrameLayout.LayoutParams(dp(40),dp(40),Gravity.TOP|Gravity.RIGHT));
        page.addView(card,new FrameLayout.LayoutParams(-1,-1,Gravity.CENTER));
        idle=new LinearLayout(this); idle.setOrientation(LinearLayout.VERTICAL); idle.setGravity(Gravity.CENTER);
        status=new TextView(this); status.setGravity(Gravity.CENTER); status.setTextColor(0xff33414a);
        idle.addView(status,new LinearLayout.LayoutParams(-1,-2));
        start=new Button(this); start.setText("Start Android"); start.setOnClickListener(v->requestStart());
        idle.addView(start,new LinearLayout.LayoutParams(-2,dp(48)));
        page.addView(idle,new FrameLayout.LayoutParams(-1,-1));
        layout.addView(page,new LinearLayout.LayoutParams(-1,0,1));
        quickBar=new LinearLayout(this);
        quickBar.setBackgroundColor(0xffe3e8ee);
        quickBar.setPadding(dp(4),dp(2),dp(4),dp(2));
        clipToGuest=button("Clip → Guest",quickBar,v->sendHostClipboardQuick());
        clipFromGuest=button("Guest → Clip",quickBar,v->copyGuestClipboardQuick());
        filesButton=button("Files",quickBar,v->startActivity(new Intent(this,TransferActivity.class)));
        clipToGuest.setTextSize(12);
        clipFromGuest.setTextSize(12);
        filesButton.setTextSize(12);
        layout.addView(quickBar,new LinearLayout.LayoutParams(-1,dp(40)));
        LinearLayout navigation=new LinearLayout(this); navigation.setBackgroundColor(Color.WHITE);
        Button androidTab=button("Android",navigation,v->{}); androidTab.setSelected(true); androidTab.setEnabled(false);
        button("Settings",navigation,v->startActivity(new Intent(this,SettingsActivity.class)));
        layout.addView(navigation,new LinearLayout.LayoutParams(-1,dp(48)));
        setContentView(layout); onGuestChanged();
    }
    @Override public void onGuestChanged() {
        super.onGuestChanged(); if (card==null) return;
        if (runtime!=null) card.geometry(runtime.width,runtime.height);
        boolean ready=runtime!=null && runtime.booted();
        boolean canTransfer=runtime!=null && runtime.canTransfer();
        card.setVisibility(ready ? View.VISIBLE : View.GONE);
        quickBar.setVisibility(ready ? View.VISIBLE : View.GONE);
        clipToGuest.setEnabled(canTransfer);
        clipFromGuest.setEnabled(canTransfer);
        filesButton.setEnabled(canTransfer);
        idle.setVisibility(ready ? View.GONE : View.VISIBLE);
        boolean busy=runtime!=null && (runtime.starting() || runtime.preparing() || runtime.stopping());
        status.setText(runtime==null ? "Connecting to Android…" : runtime.status());
        start.setText(runtime!=null && runtime.directBackend() && !runtime.hasImage() ? "Download Android "+runtime.androidVersion() : "Start Android");
        start.setVisibility(busy || ready ? View.GONE : View.VISIBLE);
        start.setEnabled(runtime!=null && runtime.canStart() && !runtime.running() && !busy);
    }
    private void sendHostClipboardQuick() {
        if (runtime==null || !runtime.canTransfer()) return;
        String text=TransferActivity.readHostClipboardText(this);
        if (text==null || text.isEmpty()) {
            Toast.makeText(this, "Host clipboard is empty", Toast.LENGTH_SHORT).show();
            return;
        }
        final String guestName="Android "+runtime.androidVersion();
        runtime.writeGuestClipboard(text, (bytes, error) -> {
            if (isDestroyed()) return;
            Toast.makeText(this, error!=null ? "Clipboard send failed: "+error : "Sent clipboard to "+guestName,
                error!=null ? Toast.LENGTH_LONG : Toast.LENGTH_SHORT).show();
        });
    }
    private void copyGuestClipboardQuick() {
        if (runtime==null || !runtime.canTransfer()) return;
        final String guestName="Android "+runtime.androidVersion();
        runtime.readGuestClipboard((text, error) -> {
            if (isDestroyed()) return;
            if (error!=null) {
                Toast.makeText(this, "Clipboard read failed: "+error, Toast.LENGTH_LONG).show();
            } else if (text==null || text.isEmpty()) {
                Toast.makeText(this, guestName+" clipboard is empty", Toast.LENGTH_SHORT).show();
            } else {
                TransferActivity.writeHostClipboardText(this, text);
                Toast.makeText(this, "Copied clipboard from "+guestName, Toast.LENGTH_SHORT).show();
            }
        });
    }
    /** Fit the container once; the guest Surface then fills it edge to edge. */
    private final class ScreenCard extends FrameLayout {
        private int width=1,height=1;
        ScreenCard() { super(MainActivity.this); }
        void geometry(int w,int h) { if(width!=w || height!=h){width=w;height=h;requestLayout();} }
        @Override protected void onMeasure(int widthSpec,int heightSpec) {
            int[] fit=new DisplayGeometry(width,height,160).fit(MeasureSpec.getSize(widthSpec),MeasureSpec.getSize(heightSpec));
            super.onMeasure(MeasureSpec.makeMeasureSpec(fit[0],MeasureSpec.EXACTLY),MeasureSpec.makeMeasureSpec(fit[1],MeasureSpec.EXACTLY));
        }
    }
}

// SPDX-License-Identifier: GPL-3.0-only
package dev.kreijstal.aosppocket.bridge;

import java.io.*;
import java.util.regex.Pattern;

/** A session's guest pixels, independent of the host window presenting them. */
public final class DisplayGeometry {
    private static final int MAGIC=0x504b543c; // v4: direct composer output and three owned RGBA slots.
    public final int width,height,densityDpi;
    public DisplayGeometry(int width,int height,int densityDpi) {
        if(width<1 || height<1 || width>8192 || height>8192 || (long)width*height>16*1024*1024 ||
                densityDpi<1 || densityDpi>1280)throw new IllegalArgumentException("Unsupported guest display geometry");
        this.width=width;this.height=height;this.densityDpi=densityDpi;
    }
    /** Scales pixel dimensions (even-aligned for gralloc/YUV) and density together. */
    public DisplayGeometry scaled(int percent) {
        if(percent<25 || percent>100)throw new IllegalArgumentException("Unsupported display scale");
        if(percent==100)return this;
        int w=Math.max(2,((width*percent+50)/100)&~1);
        int h=Math.max(2,((height*percent+50)/100)&~1);
        int d=Math.max(120,(densityDpi*percent+50)/100);
        return new DisplayGeometry(w,h,d);
    }
    public int[] fit(int availableWidth,int availableHeight) {
        int w=Math.max(1,availableWidth),h=Math.max(1,availableHeight);
        if((long)w*height<=(long)h*width)h=Math.max(1,(int)((long)w*height/width));
        else w=Math.max(1,(int)((long)h*width/height));
        return new int[]{w,h};
    }
    public int maximumFrameBytes(){return Math.toIntExact((long)width*height*4+1024*1024);}
    public void write(DataOutput output) throws IOException {
        output.writeInt(MAGIC);output.writeInt(width);output.writeInt(height);output.writeInt(densityDpi);
    }
    public static DisplayGeometry read(DataInput input) throws IOException {
        if(input.readInt()!=MAGIC)throw new IOException("Unsupported guest display protocol");
        try{return new DisplayGeometry(input.readInt(),input.readInt(),input.readInt());}
        catch(IllegalArgumentException invalid){throw new IOException("Invalid guest display handshake",invalid);}
    }
    private static String property(String source,String key,int value) {
        Pattern pattern=Pattern.compile("(?m)^"+Pattern.quote(key)+"=.*$");
        if(pattern.matcher(source).find())return pattern.matcher(source).replaceAll(key+"="+value);
        return source+(source.endsWith("\n")?"":"\n")+key+"="+value+"\n";
    }
    public String properties(String source) {
        source=property(source,"ro.boot.redroid_width",width);
        source=property(source,"ro.boot.redroid_height",height);
        return property(source,"ro.sf.lcd_density",densityDpi);
    }
    /** Like VMOS, the guest's frame rate defaults to the host display's refresh rate. */
    public String properties(String source,int refreshHz) {
        if(refreshHz<1 || refreshHz>120)throw new IllegalArgumentException("Unsupported guest refresh rate");
        return property(properties(source),"ro.boot.redroid_fps",refreshHz);
    }
    @Override public boolean equals(Object value) {
        if(!(value instanceof DisplayGeometry))return false;
        DisplayGeometry other=(DisplayGeometry)value;
        return width==other.width && height==other.height && densityDpi==other.densityDpi;
    }
    @Override public int hashCode(){return (width*31+height)*31+densityDpi;}
    @Override public String toString(){return width+" × "+height+" · "+densityDpi+" dpi";}
}

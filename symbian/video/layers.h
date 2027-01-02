// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "../app/display.h"
#include "guard.h"
#include <GLES2/gl2.h>
#include <cstring>
#include <string>

// One small shader per kind of layer. The compiler of the phone runs out of
// registers at about nine live vectors, and only reports it at the first
// draw, so a shader which knows all layers cannot work there. See the GPU
// probe. Layers are drawn from back to front. The alpha of the target tells
// whether the pixel on top is a second target of blending.
namespace belle::layers {
enum Kind : unsigned { Text16, Text256, Affine, Extended, Bitmap8, Bitmap16, Scene, Objects, Flat, Kinds };
constexpr const char *names[Kinds] = {"text16", "text256", "affine", "extended", "bitmap8", "bitmap16", "scene", "objects", "flat"};

constexpr char vertex[] = "attribute vec2 pos;void main(){gl_Position=vec4(pos,0.,1.);}";
// The GPU of the phone has no exact division: 8/8 may be a bit less than 1, and
// then mod(8,8) is 8. So whole numbers are multiplied by the exact inverse of a
// power of two, as in rem(x, 8, 1/8), or get a margin before floor. The build
// option MELONDS_COARSE_DIVISION shows mistakes on a desktop.
// Units of 512-byte rows of VRAM avoid 19-bit addresses.
constexpr char fragment[] = R"(
precision highp float;
float rem(float x,float n,float r){return x-n*floor(x*r);}
vec2 rem(vec2 x,float n,float r){return x-n*floor(x*r);}
// n is any whole number
vec2 repeat(vec2 x,vec2 n){return x-n*floor(x/n+.0004);}
uniform sampler2D tiles, palette, objects, masks, scene, colors, cutouts;
// Tile and map rows, then what the kind needs
uniform vec4 map, origin;
uniform vec2 scroll, bounds;
uniform float pitch;
// Gain and offset of the color, alpha, OBJ priority
uniform vec4 tone;
// Share of the weight in the color, whether alpha holds the other weight
uniform vec4 part;
#ifdef FULL
uniform vec4 gate;   // window bit of the layer, state of the effect bit or -1, layers in the OBJ window, X offset of 3D
uniform vec4 extra;  // first row of the extended palette or -1, mosaic size
float bit(float x,float n){return rem(floor(x/n+.001),2.,.5);}
#endif
vec4 row(float r,float c) {
    return floor(texture2D(tiles,vec2((floor(c*.25)+.5)*.0078125,(r+.5)*pitch))*255.+.5);
}
float pick(vec4 v,float n) {
    return dot(v,vec4(equal(vec4(rem(n,4.,.25)),vec4(0.,1.,2.,3.))));
}
void main() {
    vec2 at=floor(gl_FragCoord.xy);
#ifdef FULL
    if(gate.x>0.) {
        vec2 uv=(at+.5)/vec2(256.,192.);
        float win=floor(texture2D(masks,uv).r*255.+.5);
        // Outside of the rectangular windows the OBJ window decides.
        if(win>127.5) win=texture2D(cutouts,uv).g>.01?gate.z:win-128.;
        if(bit(win,gate.x)<.5||(gate.y>=0.&&bit(win,32.)!=gate.y)) discard;
    }
    at-=repeat(at,extra.yz);
#endif
    vec3 c=vec3(0.);
    float weight=1., other=0.;
#if KIND < 2
    vec2 p=rem(at+scroll,512.,.001953125), t=rem(p,8.,.125);
    vec2 cell=rem(floor(p*.125),32.,.03125);
    float column=cell.x*2.+64.*rem(cell.y,8.,.125);
    vec4 e=row(map.y+floor(cell.y*.125)+dot(floor(p*.00390625),map.zw),column);
    vec2 entry=rem(column,4.,.25)<2.?e.rg:e.ba;
    float high=floor(entry.y*.25);
    t=mix(t,7.-t,vec2(rem(high,2.,.5),rem(floor(high*.5),2.,.5)));
    float tile=entry.x+rem(entry.y,4.,.25)*256., line=floor(entry.y*.0625);
#if KIND == 0
    float offset=rem(tile,16.,.0625)*32.+t.y*4.+floor(t.x*.5);
    float index=pick(row(map.x+floor(tile*.0625),offset),offset);
    high=floor(index*.0625);
    index=rem(t.x,2.,.5)<1.?index-high*16.:high;
    if(index<.5) discard;
    c=texture2D(palette,vec2((index+line*16.+.5)*.00390625,.25)).rgb;
#else
    float offset=rem(tile,8.,.125)*64.+t.y*8.+t.x;
    float index=pick(row(map.x+floor(tile*.125),offset),offset);
#endif
#elif KIND < 6
    vec2 p=floor(origin.xy+origin.zw*at.x+scroll*at.y);
    if(map.z<.5&&(min(p.x,p.y)<0.||any(greaterThanEqual(p,bounds)))) discard;
    p=repeat(p,bounds);
#if KIND < 4
    vec2 t=rem(p,8.,.125), cell=floor(p*.125);
    // map.w: rows of the map per 512 bytes
    float down=floor(cell.y/map.w+.001);
    float column=(cell.y-down*map.w)*bounds.x*.125+cell.x;
#if KIND == 2
    float tile=pick(row(map.y+down,column),column);
#else
    column*=2.;
    vec4 e=row(map.y+down,column);
    vec2 entry=rem(column,4.,.25)<2.?e.rg:e.ba;
    float high=floor(entry.y*.25);
    t=mix(t,7.-t,vec2(rem(high,2.,.5),rem(floor(high*.5),2.,.5)));
    float tile=entry.x+rem(entry.y,4.,.25)*256., line=floor(entry.y*.0625);
#endif
    float offset=rem(tile,8.,.125)*64.+t.y*8.+t.x;
    float index=pick(row(map.x+floor(tile*.125),offset),offset);
#else
    // map.w: bytes per pixel
    float line512=p.y*(bounds.x*map.w*.001953125);
    float byte=fract(line512)*512.+p.x*map.w;
    float pos=rem(byte,512.,.001953125);
    vec4 e=row(map.y+floor(line512)+floor(byte*.001953125),pos);
#if KIND == 4
    float index=pick(e,pos);
#else
    vec2 pair=rem(pos,4.,.25)<2.?e.rg:e.ba;
    // map.x: 1 for a film, which has no transparent pixels
    if(pair.y<128.&&map.x<.5) discard;
    float high=floor(pair.x*.03125);
    c=vec3(pair.x-high*32.,high+8.*rem(pair.y,4.,.25),rem(floor(pair.y*.25),32.,.03125))*(2./255.);
#endif
#endif
#endif
#if KIND == 1 || KIND == 2 || KIND == 3 || KIND == 4
    if(index<.5) discard;
#if defined(FULL) && (KIND == 1 || KIND == 3)
    if(extra.x>=0.) c=texture2D(colors,vec2((index+.5)*.00390625,(extra.x+line+.5)/80.)).rgb;
    else
#endif
    c=texture2D(palette,vec2((index+.5)*.00390625,.25)).rgb;
#endif
#if KIND == 6
    vec2 uv=(at+.5)/vec2(256.,192.);
#ifdef FULL
    uv.x+=gate.w*.00390625;
    if(uv.x<0.||uv.x>1.) discard;
#endif
    // map.x: 0 for 8 bits per channel, 1 for DS units, 2 for associated alpha
    vec4 raw=floor(texture2D(scene,uv)*255.+.5);
    float a=map.x==1.?raw.a:floor(raw.a*.125);
    if(a<.5) discard;
    c=map.x==1.?raw.rgb:floor(raw.rgb*.25);
    if(map.x>1.5&&a<31.) c=min(vec3(63.),floor(raw.rgb*(63.75/raw.a)+.5));
    c/=255.;
    weight=(a+1.)*.03125;
    other=1.-weight;
    if(a>30.5) other=0.;
#endif
#if KIND == 7
    vec4 o=floor(texture2D(objects,(at+.5)/vec2(256.,192.))*255.+.5);
    // tone.w: priority. map.x: 0 for solid, 1 for translucent
    float semi=o.a>127.5?1.:0.;
    if(rem(floor(o.b*.25),2.,.5)<.5||rem(o.b,4.,.25)!=tone.w||semi==1.-map.x) discard;
    if(o.g>127.5) {
        float high=floor(o.r*.03125);
        c=vec3(o.r-high*32.,high+8.*rem(o.g,4.,.25),rem(floor(o.g*.25),32.,.03125))*(2./255.);
    }
    else c=texture2D(palette,vec2((o.r+.5)*.00390625,.75)).rgb;
    weight=o.a>191.5?(o.a-192.)*.0625:map.z;
    other=o.a>191.5?1.-weight:map.w;
#endif
    gl_FragColor=vec4((c*tone.x+tone.y)*(part.x+part.y*weight),part.z>0.?other:tone.z)+.0005;
}
)";

// Objects with windows and extended palettes. An earlier form, with some of the
// texture reads inside of branches and after a discard, hung the GPU of the phone
// at its first draw without a GL error. The exact cause is unknown: the GPU does
// support branches, and simpler shaders with such reads work. This form avoids
// the question: all reads are unconditional and arithmetic selects the results.
constexpr char objectsFull[] = R"(
precision highp float;
float rem(float x,float n,float r){return x-n*floor(x*r);}
uniform sampler2D palette, objects, masks, colors, cutouts;
uniform vec4 map, tone, part, gate;
void main() {
    vec2 uv=gl_FragCoord.xy/vec2(256.,192.);
    float win=floor(texture2D(masks,uv).r*255.+.5);
    float cut=step(.01,texture2D(cutouts,uv).g);
    vec4 o=floor(texture2D(objects,uv)*255.+.5);
    vec3 plain=texture2D(palette,vec2((o.r+.5)*.00390625,.75)).rgb;
    vec3 wide=texture2D(colors,vec2((o.r+.5)*.00390625,(rem(o.g,16.,.0625)+.5)/80.)).rgb;
    // Outside of the rectangular windows the OBJ window decides.
    win=mix(win,mix(win-128.,gate.z,cut),step(127.5,win));
    float hidden=step(.5,gate.x)*(1.-rem(floor(win*.0625),2.,.5));
    hidden+=step(-.5,gate.y)*abs(rem(floor(win*.03125),2.,.5)-gate.y);
    // tone.w: priority. map.x: 0 for solid, 1 for translucent
    float semi=step(127.5,o.a), given=step(191.5,o.a), direct=step(127.5,o.g);
    hidden+=1.-rem(floor(o.b*.25),2.,.5)+abs(rem(o.b,4.,.25)-tone.w)+abs(semi-map.x);
    if(hidden>.25) discard;
    float high=floor(o.r*.03125);
    vec3 color=vec3(o.r-high*32.,high+8.*rem(o.g,4.,.25),rem(floor(o.g*.25),32.,.03125))*(2./255.);
    vec3 c=mix(mix(wide,plain,rem(floor(o.g*.0625),2.,.5)),color,direct);
    float weight=mix(map.z,(o.a-192.)*.0625,given), other=mix(map.w,1.-weight,given);
    gl_FragColor=vec4((c*tone.x+tone.y)*(part.x+part.y*weight),mix(tone.z,other,part.z))+.0005;
}
)";

enum Uniform : unsigned { Map, Origin, Scroll, Bounds, Pitch, Tone, Part, Gate, Extra, Uniforms };
struct Values {
    float of[Uniforms][4]{};
    void Set(Uniform u, float x, float y = 0, float z = 0, float w = 0) {
        float *v = of[u];
        v[0] = x;
        v[1] = y;
        v[2] = z;
        v[3] = w;
    }
};
// The GPU has no blending hardware, so the driver compiles a program again for
// each blend state and color mask. The Nokia 808 seems to keep four results: a
// program with five states in a frame was compiled five times in every frame,
// which took 80 ms. So each group of states has a program of its own.
enum States : unsigned { Plain, Rest, Sum, Groups };
struct Program {
    GLuint name = 0;
    GLint at[Uniforms];
    Values sent;
    ~Program() {
        if (name)
            glDeleteProgram(name);
    }
    bool Init(unsigned kind, bool full) {
        const std::string title = std::string("layer-") + names[kind] + (full ? "-full" : "");
        std::string source = "#define KIND ";
        source += char('0' + kind);
        source += full ? "\n#define FULL\n" : "\n";
        source += fragment;
        if (kind == Objects && full)
            source = objectsFull;
        name = guard::Link(title.c_str(), vertex, source.c_str(), {"pos"},
                           kind == Scene || kind == Objects ? guard::Weighted : guard::Layers);
        if (!name)
            return false;
        glUseProgram(name);
        int unit = 0;
        for (const char *sampler : {"tiles", "palette", "objects", "masks", "scene", "colors", "cutouts"}) {
            const GLint place = glGetUniformLocation(name, sampler);
            if (place >= 0)
                glUniform1i(place, unit);
            ++unit;
        }
        unsigned i = 0;
        for (const char *uniform : {"map", "origin", "scroll", "bounds", "pitch", "tone", "part", "gate", "extra"})
            at[i++] = glGetUniformLocation(name, uniform);
        return at[Tone] >= 0 && at[Part] >= 0;
    }
    // A new program holds zeros, like sent.
    void Use(const Values &values) {
        glUseProgram(name);
        for (unsigned i = 0; i < Uniforms; ++i) {
            if (at[i] < 0 || !memcmp(sent.of[i], values.of[i], sizeof(sent.of[i])))
                continue;
            memcpy(sent.of[i], values.of[i], sizeof(sent.of[i]));
            if (i == Pitch)
                glUniform1fv(at[i], 1, sent.of[i]);
            else if (i == Scroll || i == Bounds)
                glUniform2fv(at[i], 1, sent.of[i]);
            else
                glUniform4fv(at[i], 1, sent.of[i]);
        }
    }
};
} // namespace belle::layers

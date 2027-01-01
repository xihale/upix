//! Tile layout, u8->f32 tile extraction, quadratic w*w edge-fade blending,
//! and blend finalization (matches `upix-core/src/tile_processor.rs` and
//! `upix-wasm/src/lib.rs`).

const std = @import("std");

const Vec4 = @Vector(4, f32);
const U8x4 = @Vector(4, u8);
const U32x4 = @Vector(4, u32);

pub const TileRegion = struct {
    x: u32,
    y: u32,
    width: u32,
    height: u32,
    overlap: u32,
};

/// Compute tile grid over an image of `(image_width, image_height)`.
/// Overlap is clamped to `[0, tile_size - 1]` and step to `>= 1`.
pub fn computeTileLayout(
    allocator: std.mem.Allocator,
    image_width: i32,
    image_height: i32,
    tile: i32,
    overlap: i32,
) ![]TileRegion {
    const tile_size = @max(tile, 1);
    const ov = std.math.clamp(overlap, 0, tile_size - 1);
    const step = @max(tile_size - ov, 1);

    var starts_x: std.ArrayList(i32) = .empty;
    defer starts_x.deinit(allocator);
    var starts_y: std.ArrayList(i32) = .empty;
    defer starts_y.deinit(allocator);

    var x: i32 = 0;
    while (x < image_width) {
        try starts_x.append(allocator, x);
        if (x + tile_size >= image_width) break;
        x += step;
    }
    var y: i32 = 0;
    while (y < image_height) {
        try starts_y.append(allocator, y);
        if (y + tile_size >= image_height) break;
        y += step;
    }
    if (starts_x.items.len == 0) try starts_x.append(allocator, 0);
    if (starts_y.items.len == 0) try starts_y.append(allocator, 0);

    const total = starts_x.items.len * starts_y.items.len;
    const regions = try allocator.alloc(TileRegion, total);
    var idx: usize = 0;
    for (starts_y.items) |sy| {
        for (starts_x.items) |sx| {
            regions[idx] = .{
                .x = @intCast(@max(0, sx)),
                .y = @intCast(@max(0, sy)),
                .width = @intCast(@max(0, @min(tile_size, image_width - sx))),
                .height = @intCast(@max(0, @min(tile_size, image_height - sy))),
                .overlap = @intCast(ov),
            };
            idx += 1;
        }
    }
    return regions;
}

/// Serialize `computeTileLayout` as JSON array for `upix_compute_tile_layout_json`.
/// Caller owns the returned slice.
pub fn computeTileLayoutJson(
    allocator: std.mem.Allocator,
    w: i32,
    h: i32,
    tile: i32,
    overlap: i32,
) ![]u8 {
    const regions = try computeTileLayout(allocator, w, h, tile, overlap);
    defer allocator.free(regions);

    var out: std.Io.Writer.Allocating = .init(allocator);
    errdefer out.deinit();
    var ws: std.json.Stringify = .{ .writer = &out.writer };

    try ws.beginArray();
    for (regions) |r| {
        try ws.beginObject();
        try ws.objectField("x");
        try ws.write(r.x);
        try ws.objectField("y");
        try ws.write(r.y);
        try ws.objectField("width");
        try ws.write(r.width);
        try ws.objectField("height");
        try ws.write(r.height);
        try ws.objectField("overlap");
        try ws.write(r.overlap);
        try ws.endObject();
    }
    try ws.endArray();
    return out.toOwnedSlice();
}

/// Extract one interleaved `u8` tile into normalized `0..1` `f32` buffer `out_f32`.
/// `src_channels` is the source pixel stride, `dst_channels` is the tile stride
/// (`dst_channels <= src_channels`, e.g. RGBA -> RGB).
pub fn extractTileU8(
    image_data: []const u8,
    image_width: i32,
    src_channels: i32,
    dst_channels: i32,
    region: TileRegion,
    out_f32: []f32,
) void {
    if (image_width <= 0 or src_channels <= 0 or dst_channels <= 0) return;
    const inv255: f32 = 1.0 / 255.0;
    const img_w: usize = @intCast(image_width);
    const src_c: usize = @intCast(src_channels);
    const dst_c: usize = @intCast(dst_channels);
    const rw: usize = @intCast(region.width);
    const rh: usize = @intCast(region.height);
    if (out_f32.len < rw * rh * dst_c) return;

    const copy_c = @min(src_c, dst_c);
    const inv255_v: Vec4 = @splat(inv255);
    for (0..rh) |y| {
        const src_idx = ((@as(usize, region.y) + y) * img_w + @as(usize, region.x)) * src_c;
        const dst_idx = y * rw * dst_c;
        if (src_c == dst_c) {
            const cw = rw * dst_c;
            var c: usize = 0;
            while (c + 4 <= cw) : (c += 4) {
                const raw: U8x4 = image_data[src_idx + c ..][0..4].*;
                const vf: Vec4 = @floatFromInt(@as(U32x4, raw));
                out_f32[dst_idx + c ..][0..4].* = vf * inv255_v;
            }
            while (c < cw) : (c += 1) {
                out_f32[dst_idx + c] = @as(f32, @floatFromInt(image_data[src_idx + c])) * inv255;
            }
        } else if (src_c == 4 and dst_c == 3) {
            var x: usize = 0;
            while (x + 4 <= rw) : (x += 4) {
                const s = src_idx + x * 4;
                const d = dst_idx + x * 3;
                const p0: Vec4 = @as(Vec4, @floatFromInt(@as(U32x4, @as(U8x4, image_data[s..][0..4].*)))) * inv255_v;
                const p1: Vec4 = @as(Vec4, @floatFromInt(@as(U32x4, @as(U8x4, image_data[s + 4 ..][0..4].*)))) * inv255_v;
                const p2: Vec4 = @as(Vec4, @floatFromInt(@as(U32x4, @as(U8x4, image_data[s + 8 ..][0..4].*)))) * inv255_v;
                const p3: Vec4 = @as(Vec4, @floatFromInt(@as(U32x4, @as(U8x4, image_data[s + 12 ..][0..4].*)))) * inv255_v;

                out_f32[d..][0..4].* = @shuffle(f32, p0, p1, [4]i32{ 0, 1, 2, ~@as(i32, 0) });
                out_f32[d + 4 ..][0..4].* = @shuffle(f32, p1, p2, [4]i32{ 1, 2, ~@as(i32, 0), ~@as(i32, 1) });
                out_f32[d + 8 ..][0..4].* = @shuffle(f32, p2, p3, [4]i32{ 2, ~@as(i32, 0), ~@as(i32, 1), ~@as(i32, 2) });
            }
            while (x < rw) : (x += 1) {
                const s = src_idx + x * 4;
                const d = dst_idx + x * 3;
                out_f32[d] = @as(f32, @floatFromInt(image_data[s])) * inv255;
                out_f32[d + 1] = @as(f32, @floatFromInt(image_data[s + 1])) * inv255;
                out_f32[d + 2] = @as(f32, @floatFromInt(image_data[s + 2])) * inv255;
            }
        } else {
            for (0..rw) |x| {
                const s = src_idx + x * src_c;
                const d = dst_idx + x * dst_c;
                for (0..copy_c) |c| {
                    out_f32[d + c] = @as(f32, @floatFromInt(image_data[s + c])) * inv255;
                }
                if (dst_c > copy_c) {
                    @memset(out_f32[d + copy_c .. d + dst_c], 0.0);
                }
            }
        }
    }
}

/// Allocating convenience wrapper around `extractTileU8`.
pub fn extractTileU8Alloc(
    allocator: std.mem.Allocator,
    image_data: []const u8,
    image_width: i32,
    src_channels: i32,
    dst_channels: i32,
    region: TileRegion,
) ![]f32 {
    const dst_c: usize = @intCast(@max(dst_channels, 0));
    const len = @as(usize, region.width) * @as(usize, region.height) * dst_c;
    const buf = try allocator.alloc(f32, len);
    extractTileU8(image_data, image_width, src_channels, dst_channels, region, buf);
    return buf;
}

/// Blend one processed (scaled) tile into the float accumulator with `w * w`
/// quadratic edge fade, reusing caller-provided `x_weight`/`y_weight` scratch
/// slices (must have length `>= region.width * scale_factor` and
/// `>= region.height * scale_factor`, respectively).
pub fn blendTileWithScratch(
    tile_data: []const f32,
    output_data: []f32,
    weight_data: []f32,
    output_width: i32,
    output_height: i32,
    channels: i32,
    region: TileRegion,
    scale_factor: i32,
    overlap: i32,
    x_weight: []f32,
    y_weight: []f32,
) void {
    if (output_width <= 0 or output_height <= 0 or channels <= 0) return;
    const scale_i = @max(scale_factor, 1);
    const scale_u: u32 = @intCast(scale_i);
    const out_x = region.x * scale_u;
    const out_y = region.y * scale_u;
    const out_w = region.width * scale_u;
    const out_h = region.height * scale_u;
    const out_w_usize: usize = @intCast(out_w);
    const out_h_usize: usize = @intCast(out_h);
    const out_img_w: usize = @intCast(output_width);
    const out_img_h: usize = @intCast(output_height);
    const ch_usize: usize = @intCast(channels);

    if (out_w_usize == 0 or out_h_usize == 0) return;

    const scaled_overlap = overlap * scale_i;
    const has_left_neighbor = out_x > 0;
    const has_top_neighbor = out_y > 0;
    const has_right_neighbor = out_x + out_w < @as(u32, @intCast(out_img_w));
    const has_bottom_neighbor = out_y + out_h < @as(u32, @intCast(out_img_h));

    if (scaled_overlap <= 0) {
        const ones: Vec4 = @splat(1.0);
        const row_floats = out_w_usize * ch_usize;
        for (0..out_h_usize) |y| {
            const row_pixel = (@as(usize, out_y) + y) * out_img_w + @as(usize, out_x);
            const src_row = tile_data[y * row_floats .. (y + 1) * row_floats];
            const dst_row = output_data[row_pixel * ch_usize .. (row_pixel + out_w_usize) * ch_usize];
            const w_row = weight_data[row_pixel .. row_pixel + out_w_usize];
            var i: usize = 0;
            while (i + 4 <= row_floats) : (i += 4) {
                const d: Vec4 = dst_row[i..][0..4].*;
                const s: Vec4 = src_row[i..][0..4].*;
                dst_row[i..][0..4].* = d + s;
            }
            while (i < row_floats) : (i += 1) {
                dst_row[i] += src_row[i];
            }
            var x: usize = 0;
            while (x + 4 <= out_w_usize) : (x += 4) {
                const wv: Vec4 = w_row[x..][0..4].*;
                w_row[x..][0..4].* = wv + ones;
            }
            while (x < out_w_usize) : (x += 1) {
                w_row[x] += 1.0;
            }
        }
        return;
    }

    const overlap_x: u32 = @min(@as(u32, @intCast(@max(scaled_overlap, 0))), out_w);
    const overlap_y: u32 = @min(@as(u32, @intCast(@max(scaled_overlap, 0))), out_h);
    const inv_ov_x: f32 = if (overlap_x > 0) 1.0 / @as(f32, @floatFromInt(overlap_x)) else 0.0;
    const inv_ov_y: f32 = if (overlap_y > 0) 1.0 / @as(f32, @floatFromInt(overlap_y)) else 0.0;

    for (0..out_w_usize) |x| {
        const xu: u32 = @intCast(x);
        var w: f32 = 1.0;
        if (overlap_x > 0) {
            if (has_left_neighbor and xu < overlap_x) {
                w = @as(f32, @floatFromInt(xu + 1)) * inv_ov_x;
            } else if (has_right_neighbor and xu >= out_w - overlap_x) {
                w = @as(f32, @floatFromInt(out_w - xu)) * inv_ov_x;
            }
        }
        x_weight[x] = w * w;
    }

    for (0..out_h_usize) |y| {
        const yu: u32 = @intCast(y);
        var w: f32 = 1.0;
        if (overlap_y > 0) {
            if (has_top_neighbor and yu < overlap_y) {
                w = @as(f32, @floatFromInt(yu + 1)) * inv_ov_y;
            } else if (has_bottom_neighbor and yu >= out_h - overlap_y) {
                w = @as(f32, @floatFromInt(out_h - yu)) * inv_ov_y;
            }
        }
        y_weight[y] = w * w;
    }

    for (0..out_h_usize) |y| {
        const yw = y_weight[y];
        const yw_v: Vec4 = @splat(yw);
        const row_pixel = (@as(usize, out_y) + y) * out_img_w + @as(usize, out_x);
        const src_row = tile_data[y * out_w_usize * ch_usize .. (y + 1) * out_w_usize * ch_usize];
        const dst_row = output_data[row_pixel * ch_usize .. (row_pixel + out_w_usize) * ch_usize];
        const w_row = weight_data[row_pixel .. row_pixel + out_w_usize];
        if (ch_usize == 3) {
            var x: usize = 0;
            while (x + 4 <= out_w_usize) : (x += 4) {
                const xw: Vec4 = x_weight[x..][0..4].*;
                const w: Vec4 = xw * yw_v;
                w_row[x..][0..4].* = @as(Vec4, w_row[x..][0..4].*) + w;

                const wv0 = @shuffle(f32, w, undefined, [4]i32{ 0, 0, 0, 1 });
                const wv1 = @shuffle(f32, w, undefined, [4]i32{ 1, 1, 2, 2 });
                const wv2 = @shuffle(f32, w, undefined, [4]i32{ 2, 3, 3, 3 });

                const b = x * 3;
                dst_row[b..][0..4].* = @as(Vec4, dst_row[b..][0..4].*) + @as(Vec4, src_row[b..][0..4].*) * wv0;
                dst_row[b + 4 ..][0..4].* = @as(Vec4, dst_row[b + 4 ..][0..4].*) + @as(Vec4, src_row[b + 4 ..][0..4].*) * wv1;
                dst_row[b + 8 ..][0..4].* = @as(Vec4, dst_row[b + 8 ..][0..4].*) + @as(Vec4, src_row[b + 8 ..][0..4].*) * wv2;
            }
            while (x < out_w_usize) : (x += 1) {
                const weight = x_weight[x] * yw;
                const b = x * 3;
                dst_row[b] += src_row[b] * weight;
                dst_row[b + 1] += src_row[b + 1] * weight;
                dst_row[b + 2] += src_row[b + 2] * weight;
                w_row[x] += weight;
            }
        } else if (ch_usize == 4) {
            var x: usize = 0;
            while (x + 4 <= out_w_usize) : (x += 4) {
                const xw: Vec4 = x_weight[x..][0..4].*;
                const w: Vec4 = xw * yw_v;
                w_row[x..][0..4].* = @as(Vec4, w_row[x..][0..4].*) + w;
                const b = x * 4;
                inline for (0..4) |p| {
                    const wp: Vec4 = @splat(w[p]);
                    const off = b + p * 4;
                    dst_row[off..][0..4].* = @as(Vec4, dst_row[off..][0..4].*) + @as(Vec4, src_row[off..][0..4].*) * wp;
                }
            }
            while (x < out_w_usize) : (x += 1) {
                const weight = x_weight[x] * yw;
                const wp: Vec4 = @splat(weight);
                const b = x * 4;
                dst_row[b..][0..4].* = @as(Vec4, dst_row[b..][0..4].*) + @as(Vec4, src_row[b..][0..4].*) * wp;
                w_row[x] += weight;
            }
        } else {
            for (0..out_w_usize) |x| {
                const weight = x_weight[x] * yw;
                const b = x * ch_usize;
                for (0..ch_usize) |c| {
                    dst_row[b + c] += src_row[b + c] * weight;
                }
                w_row[x] += weight;
            }
        }
    }
}

/// Blend one processed (scaled) tile into the float accumulator with `w * w`
/// quadratic edge fade, avoiding heap allocations for tiles up to 2048px per axis.
pub fn blendTile(
    allocator: std.mem.Allocator,
    tile_data: []const f32,
    output_data: []f32,
    weight_data: []f32,
    output_width: i32,
    output_height: i32,
    channels: i32,
    region: TileRegion,
    scale_factor: i32,
    overlap: i32,
) !void {
    if (output_width <= 0 or output_height <= 0 or channels <= 0) return;
    const scale_u: u32 = @intCast(@max(scale_factor, 1));
    const out_w_usize: usize = @intCast(region.width * scale_u);
    const out_h_usize: usize = @intCast(region.height * scale_u);
    if (out_w_usize == 0 or out_h_usize == 0) return;

    var stack_x: [2048]f32 = undefined;
    var stack_y: [2048]f32 = undefined;
    const x_weight = if (out_w_usize <= stack_x.len)
        stack_x[0..out_w_usize]
    else
        try allocator.alloc(f32, out_w_usize);
    defer if (out_w_usize > stack_x.len) allocator.free(x_weight);

    const y_weight = if (out_h_usize <= stack_y.len)
        stack_y[0..out_h_usize]
    else
        try allocator.alloc(f32, out_h_usize);
    defer if (out_h_usize > stack_y.len) allocator.free(y_weight);

    blendTileWithScratch(
        tile_data,
        output_data,
        weight_data,
        output_width,
        output_height,
        channels,
        region,
        scale_factor,
        overlap,
        x_weight,
        y_weight,
    );
}

inline fn clamp255ToU8(v: f32) u8 {
    if (v >= 0.0) {
        const clamped = if (v <= 255.0) v else 255.0;
        return @intFromFloat(clamped + 0.5);
    }
    return 0;
}

/// Normalize accumulated `f32` pixels by `weights`, quantize to `u8`, and
/// optionally merge a separately-scaled alpha plane.
pub fn finalizeBlendU8(
    accum: []const f32,
    weights: []const f32,
    alpha_plane: ?[]const u8,
    out_u8: []u8,
    pixel_count: usize,
    model_channels: usize,
    out_channels: usize,
) void {
    if (pixel_count == 0 or model_channels == 0 or out_channels == 0) return;

    const eps_v: Vec4 = @splat(1e-6);
    const one_v: Vec4 = @splat(1.0);
    const zero_v: Vec4 = @splat(0.0);
    const max_v: Vec4 = @splat(255.0);
    const half_v: Vec4 = @splat(0.5);

    if (model_channels == 3 and out_channels == 3) {
        var p: usize = 0;
        while (p + 4 <= pixel_count) : (p += 4) {
            const wv: Vec4 = weights[p..][0..4].*;
            const valid = wv > eps_v;
            const safe_w = @select(f32, valid, wv, one_v);
            const scale_v = @select(f32, valid, max_v / safe_w, zero_v);

            const sv0 = @shuffle(f32, scale_v, undefined, [4]i32{ 0, 0, 0, 1 });
            const sv1 = @shuffle(f32, scale_v, undefined, [4]i32{ 1, 1, 2, 2 });
            const sv2 = @shuffle(f32, scale_v, undefined, [4]i32{ 2, 3, 3, 3 });

            const b = p * 3;
            const c0 = @min(@max(@as(Vec4, accum[b..][0..4].*) * sv0, zero_v), max_v) + half_v;
            const c1 = @min(@max(@as(Vec4, accum[b + 4 ..][0..4].*) * sv1, zero_v), max_v) + half_v;
            const c2 = @min(@max(@as(Vec4, accum[b + 8 ..][0..4].*) * sv2, zero_v), max_v) + half_v;

            const q0: U8x4 = @truncate(@as(U32x4, @intFromFloat(c0)));
            const q1: U8x4 = @truncate(@as(U32x4, @intFromFloat(c1)));
            const q2: U8x4 = @truncate(@as(U32x4, @intFromFloat(c2)));
            out_u8[b..][0..4].* = q0;
            out_u8[b + 4 ..][0..4].* = q1;
            out_u8[b + 8 ..][0..4].* = q2;
        }
        while (p < pixel_count) : (p += 1) {
            const w = weights[p];
            const scale: f32 = if (w > 1e-6) 255.0 / w else 0.0;
            const b = p * 3;
            out_u8[b] = clamp255ToU8(accum[b] * scale);
            out_u8[b + 1] = clamp255ToU8(accum[b + 1] * scale);
            out_u8[b + 2] = clamp255ToU8(accum[b + 2] * scale);
        }
        return;
    }

    if (model_channels == 3 and out_channels == 4) {
        if (alpha_plane) |alpha| {
            var p: usize = 0;
            while (p + 4 <= pixel_count) : (p += 4) {
                const wv: Vec4 = weights[p..][0..4].*;
                const valid = wv > eps_v;
                const safe_w = @select(f32, valid, wv, one_v);
                const scale_v = @select(f32, valid, max_v / safe_w, zero_v);

                const sv0 = @shuffle(f32, scale_v, undefined, [4]i32{ 0, 0, 0, 1 });
                const sv1 = @shuffle(f32, scale_v, undefined, [4]i32{ 1, 1, 2, 2 });
                const sv2 = @shuffle(f32, scale_v, undefined, [4]i32{ 2, 3, 3, 3 });

                const sb = p * 3;
                const db = p * 4;
                const q0: U8x4 = @truncate(@as(U32x4, @intFromFloat(@min(@max(@as(Vec4, accum[sb..][0..4].*) * sv0, zero_v), max_v) + half_v)));
                const q1: U8x4 = @truncate(@as(U32x4, @intFromFloat(@min(@max(@as(Vec4, accum[sb + 4 ..][0..4].*) * sv1, zero_v), max_v) + half_v)));
                const q2: U8x4 = @truncate(@as(U32x4, @intFromFloat(@min(@max(@as(Vec4, accum[sb + 8 ..][0..4].*) * sv2, zero_v), max_v) + half_v)));
                const av: U8x4 = alpha[p..][0..4].*;

                out_u8[db..][0..4].* = .{ q0[0], q0[1], q0[2], av[0] };
                out_u8[db + 4 ..][0..4].* = .{ q0[3], q1[0], q1[1], av[1] };
                out_u8[db + 8 ..][0..4].* = .{ q1[2], q1[3], q2[0], av[2] };
                out_u8[db + 12 ..][0..4].* = .{ q2[1], q2[2], q2[3], av[3] };
            }
            while (p < pixel_count) : (p += 1) {
                const w = weights[p];
                const scale: f32 = if (w > 1e-6) 255.0 / w else 0.0;
                const sb = p * 3;
                const db = p * 4;
                out_u8[db] = clamp255ToU8(accum[sb] * scale);
                out_u8[db + 1] = clamp255ToU8(accum[sb + 1] * scale);
                out_u8[db + 2] = clamp255ToU8(accum[sb + 2] * scale);
                out_u8[db + 3] = alpha[p];
            }
        } else {
            var p: usize = 0;
            while (p + 4 <= pixel_count) : (p += 4) {
                const wv: Vec4 = weights[p..][0..4].*;
                const valid = wv > eps_v;
                const safe_w = @select(f32, valid, wv, one_v);
                const scale_v = @select(f32, valid, max_v / safe_w, zero_v);

                const sv0 = @shuffle(f32, scale_v, undefined, [4]i32{ 0, 0, 0, 1 });
                const sv1 = @shuffle(f32, scale_v, undefined, [4]i32{ 1, 1, 2, 2 });
                const sv2 = @shuffle(f32, scale_v, undefined, [4]i32{ 2, 3, 3, 3 });

                const sb = p * 3;
                const db = p * 4;
                const q0: U8x4 = @truncate(@as(U32x4, @intFromFloat(@min(@max(@as(Vec4, accum[sb..][0..4].*) * sv0, zero_v), max_v) + half_v)));
                const q1: U8x4 = @truncate(@as(U32x4, @intFromFloat(@min(@max(@as(Vec4, accum[sb + 4 ..][0..4].*) * sv1, zero_v), max_v) + half_v)));
                const q2: U8x4 = @truncate(@as(U32x4, @intFromFloat(@min(@max(@as(Vec4, accum[sb + 8 ..][0..4].*) * sv2, zero_v), max_v) + half_v)));

                out_u8[db..][0..4].* = .{ q0[0], q0[1], q0[2], 255 };
                out_u8[db + 4 ..][0..4].* = .{ q0[3], q1[0], q1[1], 255 };
                out_u8[db + 8 ..][0..4].* = .{ q1[2], q1[3], q2[0], 255 };
                out_u8[db + 12 ..][0..4].* = .{ q2[1], q2[2], q2[3], 255 };
            }
            while (p < pixel_count) : (p += 1) {
                const w = weights[p];
                const scale: f32 = if (w > 1e-6) 255.0 / w else 0.0;
                const sb = p * 3;
                const db = p * 4;
                out_u8[db] = clamp255ToU8(accum[sb] * scale);
                out_u8[db + 1] = clamp255ToU8(accum[sb + 1] * scale);
                out_u8[db + 2] = clamp255ToU8(accum[sb + 2] * scale);
                out_u8[db + 3] = 255;
            }
        }
        return;
    }

    for (0..pixel_count) |p| {
        const w = weights[p];
        const inv_w: f32 = if (w > 1e-6) 1.0 / w else 0.0;
        const s_base = p * model_channels;
        const d_base = p * out_channels;
        for (0..model_channels) |c| {
            const raw = accum[s_base + c] * inv_w;
            const v: f32 = if (raw >= 0.0) (if (raw <= 1.0) raw else 1.0) else 0.0;
            out_u8[d_base + c] = @intFromFloat(v * 255.0 + 0.5);
        }
        if (out_channels == 4 and model_channels == 3) {
            out_u8[d_base + 3] = if (alpha_plane) |a| a[p] else 255;
        }
    }
}

test "computeTileLayout covers image and clamps trailing tiles" {
    const testing = std.testing;
    const regions = try computeTileLayout(testing.allocator, 100, 80, 64, 16);
    defer testing.allocator.free(regions);

    // step = 48: x starts 0, 48 (48+64=112 >= 100 -> stop); y starts 0, 48
    try testing.expectEqual(@as(usize, 4), regions.len);
    try testing.expectEqual(TileRegion{ .x = 0, .y = 0, .width = 64, .height = 64, .overlap = 16 }, regions[0]);
    try testing.expectEqual(TileRegion{ .x = 48, .y = 0, .width = 52, .height = 64, .overlap = 16 }, regions[1]);
    try testing.expectEqual(TileRegion{ .x = 0, .y = 48, .width = 64, .height = 32, .overlap = 16 }, regions[2]);
    try testing.expectEqual(TileRegion{ .x = 48, .y = 48, .width = 52, .height = 32, .overlap = 16 }, regions[3]);

    const json = try computeTileLayoutJson(testing.allocator, 100, 80, 64, 16);
    defer testing.allocator.free(json);
    var parsed = try std.json.parseFromSlice([]TileRegion, testing.allocator, json, .{});
    defer parsed.deinit();
    try testing.expectEqual(@as(usize, 4), parsed.value.len);
    try testing.expectEqual(regions[1], parsed.value[1]);
}

test "extractTileU8 deinterleaves RGBA to RGB" {
    const testing = std.testing;
    // 4x2 RGBA image
    var img: [4 * 2 * 4]u8 = undefined;
    for (0..8) |p| {
        img[p * 4 + 0] = @intCast(p * 10);
        img[p * 4 + 1] = @intCast(p * 20);
        img[p * 4 + 2] = @intCast(p * 30);
        img[p * 4 + 3] = 255;
    }
    var out: [2 * 2 * 3]f32 = undefined;
    const reg = TileRegion{ .x = 1, .y = 0, .width = 2, .height = 2, .overlap = 0 };
    extractTileU8(&img, 4, 4, 3, reg, &out);

    // Pixel (1,0) is index 1 -> (10, 20, 30)
    try testing.expectApproxEqAbs(@as(f32, 10.0 / 255.0), out[0], 1e-6);
    try testing.expectApproxEqAbs(@as(f32, 20.0 / 255.0), out[1], 1e-6);
    try testing.expectApproxEqAbs(@as(f32, 30.0 / 255.0), out[2], 1e-6);
    // Pixel (1,1) is index 5 -> (50, 100, 150)
    try testing.expectApproxEqAbs(@as(f32, 50.0 / 255.0), out[6], 1e-6);
    try testing.expectApproxEqAbs(@as(f32, 100.0 / 255.0), out[7], 1e-6);
    try testing.expectApproxEqAbs(@as(f32, 150.0 / 255.0), out[8], 1e-6);
}

test "blendTile and finalizeBlendU8 reconstruct constant image with overlap" {
    const testing = std.testing;
    const w: i32 = 16;
    const h: i32 = 8;
    const scale: i32 = 2;
    const out_w = w * scale;
    const out_h = h * scale;
    const out_px: usize = @intCast(out_w * out_h);

    const regions = try computeTileLayout(testing.allocator, w, h, 10, 4);
    defer testing.allocator.free(regions);

    var img: [16 * 8 * 4]u8 = undefined;
    for (0..16 * 8) |p| {
        img[p * 4 + 0] = 64;
        img[p * 4 + 1] = 128;
        img[p * 4 + 2] = 200;
        img[p * 4 + 3] = 77;
    }

    const accum = try testing.allocator.alloc(f32, out_px * 3);
    defer testing.allocator.free(accum);
    @memset(accum, 0.0);
    const weights = try testing.allocator.alloc(f32, out_px);
    defer testing.allocator.free(weights);
    @memset(weights, 0.0);

    for (regions) |reg| {
        const tile_in = try extractTileU8Alloc(testing.allocator, &img, w, 4, 3, reg);
        defer testing.allocator.free(tile_in);

        // Simulate 2x nearest upscale
        const tw_out = reg.width * @as(u32, @intCast(scale));
        const th_out = reg.height * @as(u32, @intCast(scale));
        const tile_out = try testing.allocator.alloc(f32, tw_out * th_out * 3);
        defer testing.allocator.free(tile_out);
        for (0..th_out) |oy| {
            for (0..tw_out) |ox| {
                const sx = ox / 2;
                const sy = oy / 2;
                const si = (sy * reg.width + sx) * 3;
                const di = (oy * tw_out + ox) * 3;
                @memcpy(tile_out[di .. di + 3], tile_in[si .. si + 3]);
            }
        }
        try blendTile(testing.allocator, tile_out, accum, weights, out_w, out_h, 3, reg, scale, 4);
    }

    const alpha = try testing.allocator.alloc(u8, out_px);
    defer testing.allocator.free(alpha);
    @memset(alpha, 77);
    const out_u8 = try testing.allocator.alloc(u8, out_px * 4);
    defer testing.allocator.free(out_u8);

    finalizeBlendU8(accum, weights, alpha, out_u8, out_px, 3, 4);
    for (0..out_px) |p| {
        try testing.expectEqual(@as(u8, 64), out_u8[p * 4 + 0]);
        try testing.expectEqual(@as(u8, 128), out_u8[p * 4 + 1]);
        try testing.expectEqual(@as(u8, 200), out_u8[p * 4 + 2]);
        try testing.expectEqual(@as(u8, 77), out_u8[p * 4 + 3]);
    }
}

test "extractTileU8 SIMD matches scalar across aligned and odd widths" {
    const testing = std.testing;
    const widths = [_]u32{ 1, 2, 3, 4, 5, 7, 8, 13 };
    const inv255: f32 = 1.0 / 255.0;

    for (widths) |tw| {
        const img_w: i32 = @intCast(tw + 3);
        const img_h: usize = 3;
        const img_w_u: usize = @intCast(img_w);

        // Contiguous RGB (3 -> 3)
        {
            const img = try testing.allocator.alloc(u8, img_w_u * img_h * 3);
            defer testing.allocator.free(img);
            for (img, 0..) |*v, i| v.* = @intCast((i * 37 + 11) % 256);

            const reg = TileRegion{ .x = 1, .y = 1, .width = tw, .height = 2, .overlap = 0 };
            const out = try extractTileU8Alloc(testing.allocator, img, img_w, 3, 3, reg);
            defer testing.allocator.free(out);

            for (0..2) |y| {
                for (0..@as(usize, tw) * 3) |c| {
                    const src_i = ((1 + y) * img_w_u + 1) * 3 + c;
                    const expected = @as(f32, @floatFromInt(img[src_i])) * inv255;
                    try testing.expectEqual(expected, out[y * tw * 3 + c]);
                }
            }
        }

        // RGBA -> RGB (4 -> 3)
        {
            const img = try testing.allocator.alloc(u8, img_w_u * img_h * 4);
            defer testing.allocator.free(img);
            for (img, 0..) |*v, i| v.* = @intCast((i * 53 + 7) % 256);

            const reg = TileRegion{ .x = 2, .y = 0, .width = tw, .height = 2, .overlap = 0 };
            const out = try extractTileU8Alloc(testing.allocator, img, img_w, 4, 3, reg);
            defer testing.allocator.free(out);

            for (0..2) |y| {
                for (0..@as(usize, tw)) |x| {
                    const s = (y * img_w_u + (2 + x)) * 4;
                    const d = (y * tw + x) * 3;
                    for (0..3) |c| {
                        const expected = @as(f32, @floatFromInt(img[s + c])) * inv255;
                        try testing.expectEqual(expected, out[d + c]);
                    }
                }
            }
        }
    }
}

test "blendTileWithScratch SIMD matches scalar for 3ch and 4ch with zero and positive overlap" {
    const testing = std.testing;
    const widths = [_]u32{ 1, 3, 4, 5, 7, 11 };
    const overlaps = [_]i32{ 0, 2 };
    const channel_counts = [_]i32{ 3, 4 };

    for (channel_counts) |ch| {
        const ch_u: usize = @intCast(ch);
        for (overlaps) |ov| {
            for (widths) |tw| {
                const out_w: i32 = @intCast(tw + 2);
                const out_h: i32 = 5;
                const out_px: usize = @intCast(out_w * out_h);
                const reg = TileRegion{ .x = 1, .y = 1, .width = tw, .height = 3, .overlap = @intCast(ov) };

                const tile = try testing.allocator.alloc(f32, @as(usize, tw) * 3 * ch_u);
                defer testing.allocator.free(tile);
                for (tile, 0..) |*v, i| v.* = @as(f32, @floatFromInt((i * 29 + 5) % 256)) / 255.0;

                const accum = try testing.allocator.alloc(f32, out_px * ch_u);
                defer testing.allocator.free(accum);
                @memset(accum, 0.25);
                const weights = try testing.allocator.alloc(f32, out_px);
                defer testing.allocator.free(weights);
                @memset(weights, 0.5);

                try blendTile(testing.allocator, tile, accum, weights, out_w, out_h, ch, reg, 1, ov);

                // Compute scalar reference
                const ref_accum = try testing.allocator.alloc(f32, out_px * ch_u);
                defer testing.allocator.free(ref_accum);
                @memset(ref_accum, 0.25);
                const ref_weights = try testing.allocator.alloc(f32, out_px);
                defer testing.allocator.free(ref_weights);
                @memset(ref_weights, 0.5);

                const ov_x: u32 = if (ov > 0) @min(@as(u32, @intCast(ov)), tw) else 0;
                const ov_y: u32 = if (ov > 0) @min(@as(u32, @intCast(ov)), 3) else 0;
                const inv_ov_x: f32 = if (ov_x > 0) 1.0 / @as(f32, @floatFromInt(ov_x)) else 0.0;
                const inv_ov_y: f32 = if (ov_y > 0) 1.0 / @as(f32, @floatFromInt(ov_y)) else 0.0;

                for (0..3) |y| {
                    var wy: f32 = 1.0;
                    if (ov_y > 0) {
                        const yu: u32 = @intCast(y);
                        if (yu < ov_y) {
                            wy = @as(f32, @floatFromInt(yu + 1)) * inv_ov_y;
                        } else if (yu >= 3 - ov_y) {
                            wy = @as(f32, @floatFromInt(3 - yu)) * inv_ov_y;
                        }
                        wy = wy * wy;
                    }
                    for (0..tw) |x| {
                        var wx: f32 = 1.0;
                        if (ov_x > 0) {
                            const xu: u32 = @intCast(x);
                            if (xu < ov_x) {
                                wx = @as(f32, @floatFromInt(xu + 1)) * inv_ov_x;
                            } else if (xu >= tw - ov_x) {
                                wx = @as(f32, @floatFromInt(tw - xu)) * inv_ov_x;
                            }
                            wx = wx * wx;
                        }
                        const w = if (ov <= 0) @as(f32, 1.0) else wx * wy;
                        const dst_px = (1 + y) * @as(usize, @intCast(out_w)) + (1 + x);
                        const src_b = (y * tw + x) * ch_u;
                        const dst_b = dst_px * ch_u;
                        for (0..ch_u) |c| {
                            ref_accum[dst_b + c] += tile[src_b + c] * w;
                        }
                        ref_weights[dst_px] += w;
                    }
                }

                for (ref_accum, accum) |r, a| {
                    try testing.expectApproxEqAbs(r, a, 1e-6);
                }
                for (ref_weights, weights) |r, a| {
                    try testing.expectApproxEqAbs(r, a, 1e-6);
                }
            }
        }
    }
}

test "finalizeBlendU8 SIMD matches scalar across odd pixel counts and clamping edges" {
    const testing = std.testing;
    const counts = [_]usize{ 1, 3, 4, 5, 7, 13 };

    for (counts) |px| {
        const accum = try testing.allocator.alloc(f32, px * 3);
        defer testing.allocator.free(accum);
        const weights = try testing.allocator.alloc(f32, px);
        defer testing.allocator.free(weights);
        const alpha = try testing.allocator.alloc(u8, px);
        defer testing.allocator.free(alpha);

        for (0..px) |p| {
            // Exercise zero weight, normal weights, negative values, and >1.0 overflow.
            weights[p] = if (p == 0) 0.0 else 0.5 + @as(f32, @floatFromInt(p % 5)) * 0.35;
            accum[p * 3 + 0] = -0.25 * weights[p];
            accum[p * 3 + 1] = (@as(f32, @floatFromInt((p * 47) % 256)) / 255.0) * weights[p];
            accum[p * 3 + 2] = 1.4 * weights[p];
            alpha[p] = @intCast((p * 31 + 17) % 256);
        }

        // 3 -> 3
        {
            const out = try testing.allocator.alloc(u8, px * 3);
            defer testing.allocator.free(out);
            finalizeBlendU8(accum, weights, null, out, px, 3, 3);
            for (0..px) |p| {
                const w = weights[p];
                const scale: f32 = if (w > 1e-6) 255.0 / w else 0.0;
                for (0..3) |c| {
                    try testing.expectEqual(clamp255ToU8(accum[p * 3 + c] * scale), out[p * 3 + c]);
                }
            }
        }

        // 3 -> 4 with alpha plane
        {
            const out = try testing.allocator.alloc(u8, px * 4);
            defer testing.allocator.free(out);
            finalizeBlendU8(accum, weights, alpha, out, px, 3, 4);
            for (0..px) |p| {
                const w = weights[p];
                const scale: f32 = if (w > 1e-6) 255.0 / w else 0.0;
                for (0..3) |c| {
                    try testing.expectEqual(clamp255ToU8(accum[p * 3 + c] * scale), out[p * 4 + c]);
                }
                try testing.expectEqual(alpha[p], out[p * 4 + 3]);
            }
        }

        // 3 -> 4 without alpha plane (opaque 255)
        {
            const out = try testing.allocator.alloc(u8, px * 4);
            defer testing.allocator.free(out);
            finalizeBlendU8(accum, weights, null, out, px, 3, 4);
            for (0..px) |p| {
                const w = weights[p];
                const scale: f32 = if (w > 1e-6) 255.0 / w else 0.0;
                for (0..3) |c| {
                    try testing.expectEqual(clamp255ToU8(accum[p * 3 + c] * scale), out[p * 4 + c]);
                }
                try testing.expectEqual(@as(u8, 255), out[p * 4 + 3]);
            }
        }
    }
}

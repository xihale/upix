//! Separable Lanczos-3 and Catmull-Rom bicubic resampler for 1-4 interleaved `u8`
//! channels with streaming horizontal row ring buffer, premultiplied alpha for
//! 2- and 4-channel buffers, and `@Vector(4, f32)` SIMD128 accumulation.

const std = @import("std");

const Vec4 = @Vector(4, f32);

pub const Filter = enum(u32) {
    lanczos3 = 0,
    bicubic = 1,
};

pub const ResizeError = error{
    InvalidDimensions,
    UnsupportedChannels,
    BufferTooSmall,
    Overflow,
    OutOfMemory,
};

const TapPlan = struct {
    starts: []u32,
    counts: []u32,
    offsets: []u32,
    weights: []f32,
    max_count: u32,

    fn deinit(self: *TapPlan, allocator: std.mem.Allocator) void {
        allocator.free(self.starts);
        allocator.free(self.counts);
        allocator.free(self.offsets);
        allocator.free(self.weights);
    }
};

inline fn sinc(x: f64) f64 {
    if (@abs(x) < 1e-8) return 1.0;
    const pix = std.math.pi * x;
    return @sin(pix) / pix;
}

inline fn lanczos3Weight(x: f64) f64 {
    const ax = @abs(x);
    if (ax >= 3.0) return 0.0;
    return sinc(ax) * sinc(ax / 3.0);
}

inline fn bicubicWeight(x: f64) f64 {
    const ax = @abs(x);
    if (ax < 1.0) return (1.5 * ax - 2.5) * ax * ax + 1.0;
    if (ax < 2.0) return ((-0.5 * ax + 2.5) * ax - 4.0) * ax + 2.0;
    return 0.0;
}

fn buildTapPlan(
    allocator: std.mem.Allocator,
    src_dim: u32,
    dst_dim: u32,
    filter: Filter,
) ResizeError!TapPlan {
    const dst_len: usize = @intCast(dst_dim);
    const radius: f64 = if (filter == .bicubic) 2.0 else 3.0;
    const scale: f64 = @as(f64, @floatFromInt(src_dim)) / @as(f64, @floatFromInt(dst_dim));
    const filter_scale: f64 = @max(1.0, scale);
    const support: f64 = radius * filter_scale;

    const starts = try allocator.alloc(u32, dst_len);
    errdefer allocator.free(starts);
    const counts = try allocator.alloc(u32, dst_len);
    errdefer allocator.free(counts);
    const offsets = try allocator.alloc(u32, dst_len);
    errdefer allocator.free(offsets);

    var weights_list: std.ArrayList(f32) = .empty;
    errdefer weights_list.deinit(allocator);

    const est_taps: usize = @intFromFloat(@ceil(2.0 * support) + 2.0);
    if (std.math.mul(usize, dst_len, est_taps)) |cap| {
        try weights_list.ensureTotalCapacity(allocator, cap);
    } else |_| {}

    const max_src_i: i64 = @as(i64, @intCast(src_dim)) - 1;
    var max_count: u32 = 1;

    var tmp_w: std.ArrayList(f64) = .empty;
    defer tmp_w.deinit(allocator);

    for (0..dst_len) |dst_idx| {
        const center = (@as(f64, @floatFromInt(dst_idx)) + 0.5) * scale - 0.5;
        var first_i: i64 = @intFromFloat(@floor(center - support));
        var last_i: i64 = @intFromFloat(@ceil(center + support));
        if (first_i < 0) first_i = 0;
        if (last_i > max_src_i) last_i = max_src_i;

        const first: u32 = @intCast(first_i);
        const count: u32 = @intCast(last_i - first_i + 1);

        tmp_w.clearRetainingCapacity();
        try tmp_w.ensureTotalCapacity(allocator, count);

        var sum: f64 = 0.0;
        for (0..count) |k| {
            const dist = (@as(f64, @floatFromInt(first + @as(u32, @intCast(k)))) - center) / filter_scale;
            const val = switch (filter) {
                .bicubic => bicubicWeight(dist),
                .lanczos3 => lanczos3Weight(dist),
            };
            tmp_w.appendAssumeCapacity(val);
            sum += val;
        }

        offsets[dst_idx] = @intCast(weights_list.items.len);
        if (@abs(sum) > 1e-12) {
            const inv_sum = 1.0 / sum;
            starts[dst_idx] = first;
            counts[dst_idx] = count;
            if (count > max_count) max_count = count;
            try weights_list.ensureUnusedCapacity(allocator, count);
            for (tmp_w.items) |w| {
                weights_list.appendAssumeCapacity(@floatCast(w * inv_sum));
            }
        } else {
            const rounded: i64 = @intFromFloat(@floor(center + 0.5));
            const nearest: u32 = @intCast(std.math.clamp(rounded, 0, max_src_i));
            starts[dst_idx] = nearest;
            counts[dst_idx] = 1;
            try weights_list.append(allocator, 1.0);
        }
    }

    const weights = try weights_list.toOwnedSlice(allocator);
    return .{
        .starts = starts,
        .counts = counts,
        .offsets = offsets,
        .weights = weights,
        .max_count = max_count,
    };
}

inline fn clampU8(v: f32) u8 {
    if (!(v > 0.0)) return 0;
    if (v >= 255.0) return 255;
    return @intFromFloat(v + 0.5);
}

fn computeHorizontalRowRgba(
    src_row: []const u8,
    ring_row: []f32,
    dst_w: usize,
    plan_x: *const TapPlan,
) void {
    const inv255: f32 = 1.0 / 255.0;
    const starts = plan_x.starts;
    const counts = plan_x.counts;
    const offsets = plan_x.offsets;
    const weights = plan_x.weights;

    for (0..dst_w) |x| {
        const start: usize = starts[x];
        const count: usize = counts[x];
        const w_off: usize = offsets[x];

        var acc: Vec4 = @splat(0.0);
        for (0..count) |k| {
            const w = weights[w_off + k];
            const px_off = (start + k) * 4;
            const r: f32 = @floatFromInt(src_row[px_off]);
            const g: f32 = @floatFromInt(src_row[px_off + 1]);
            const b: f32 = @floatFromInt(src_row[px_off + 2]);
            const a: f32 = @floatFromInt(src_row[px_off + 3]);
            const wa = w * (a * inv255);
            acc += Vec4{ r, g, b, a } * Vec4{ wa, wa, wa, w };
        }
        ring_row[x * 4 ..][0..4].* = acc;
    }
}

fn computeHorizontalRowRgb(
    src_row: []const u8,
    ring_row: []f32,
    dst_w: usize,
    plan_x: *const TapPlan,
) void {
    const starts = plan_x.starts;
    const counts = plan_x.counts;
    const offsets = plan_x.offsets;
    const weights = plan_x.weights;

    for (0..dst_w) |x| {
        const start: usize = starts[x];
        const count: usize = counts[x];
        const w_off: usize = offsets[x];

        var acc: Vec4 = @splat(0.0);
        for (0..count) |k| {
            const w_vec: Vec4 = @splat(weights[w_off + k]);
            const px_off = (start + k) * 3;
            const pix: Vec4 = .{
                @floatFromInt(src_row[px_off]),
                @floatFromInt(src_row[px_off + 1]),
                @floatFromInt(src_row[px_off + 2]),
                0.0,
            };
            acc += pix * w_vec;
        }
        const dst_off = x * 3;
        ring_row[dst_off] = acc[0];
        ring_row[dst_off + 1] = acc[1];
        ring_row[dst_off + 2] = acc[2];
    }
}

fn computeHorizontalRowGa(
    src_row: []const u8,
    ring_row: []f32,
    dst_w: usize,
    plan_x: *const TapPlan,
) void {
    const inv255: f32 = 1.0 / 255.0;
    const starts = plan_x.starts;
    const counts = plan_x.counts;
    const offsets = plan_x.offsets;
    const weights = plan_x.weights;

    for (0..dst_w) |x| {
        const start: usize = starts[x];
        const count: usize = counts[x];
        const w_off: usize = offsets[x];

        var acc: Vec4 = @splat(0.0);
        var k: usize = 0;
        while (k + 2 <= count) : (k += 2) {
            const w0 = weights[w_off + k];
            const w1 = weights[w_off + k + 1];
            const px0 = (start + k) * 2;
            const raw: @Vector(4, u8) = src_row[px0..][0..4].*;
            const pix: Vec4 = @floatFromInt(@as(@Vector(4, u32), raw));
            const wa0 = w0 * (pix[1] * inv255);
            const wa1 = w1 * (pix[3] * inv255);
            acc += pix * Vec4{ wa0, w0, wa1, w1 };
        }
        var sum_g: f32 = acc[0] + acc[2];
        var sum_a: f32 = acc[1] + acc[3];
        while (k < count) : (k += 1) {
            const w = weights[w_off + k];
            const px_off = (start + k) * 2;
            const g: f32 = @floatFromInt(src_row[px_off]);
            const a: f32 = @floatFromInt(src_row[px_off + 1]);
            sum_g += g * (w * (a * inv255));
            sum_a += a * w;
        }
        const dst_off = x * 2;
        ring_row[dst_off] = sum_g;
        ring_row[dst_off + 1] = sum_a;
    }
}

fn computeHorizontalRowGray(
    src_row: []const u8,
    ring_row: []f32,
    dst_w: usize,
    plan_x: *const TapPlan,
) void {
    const starts = plan_x.starts;
    const counts = plan_x.counts;
    const offsets = plan_x.offsets;
    const weights = plan_x.weights;

    for (0..dst_w) |x| {
        const start: usize = starts[x];
        const count: usize = counts[x];
        const w_off: usize = offsets[x];

        var acc_v: Vec4 = @splat(0.0);
        var k: usize = 0;
        while (k + 4 <= count) : (k += 4) {
            const wv: Vec4 = weights[w_off + k ..][0..4].*;
            const raw: @Vector(4, u8) = src_row[start + k ..][0..4].*;
            const sv: Vec4 = @floatFromInt(@as(@Vector(4, u32), raw));
            acc_v += sv * wv;
        }
        var sum: f32 = @reduce(.Add, acc_v);
        while (k < count) : (k += 1) {
            sum += @as(f32, @floatFromInt(src_row[start + k])) * weights[w_off + k];
        }
        ring_row[x] = sum;
    }
}

fn accumulateVerticalInit4(
    acc_row: []f32,
    r0: []const f32,
    r1: []const f32,
    r2: []const f32,
    r3: []const f32,
    w0: f32,
    w1: f32,
    w2: f32,
    w3: f32,
) void {
    const len = acc_row.len;
    const wv0: Vec4 = @splat(w0);
    const wv1: Vec4 = @splat(w1);
    const wv2: Vec4 = @splat(w2);
    const wv3: Vec4 = @splat(w3);
    var i: usize = 0;
    while (i + 16 <= len) : (i += 16) {
        inline for (0..4) |u| {
            const off = i + u * 4;
            const v0: Vec4 = r0[off..][0..4].*;
            const v1: Vec4 = r1[off..][0..4].*;
            const v2: Vec4 = r2[off..][0..4].*;
            const v3: Vec4 = r3[off..][0..4].*;
            acc_row[off..][0..4].* = (v0 * wv0 + v1 * wv1) + (v2 * wv2 + v3 * wv3);
        }
    }
    while (i + 4 <= len) : (i += 4) {
        const v0: Vec4 = r0[i..][0..4].*;
        const v1: Vec4 = r1[i..][0..4].*;
        const v2: Vec4 = r2[i..][0..4].*;
        const v3: Vec4 = r3[i..][0..4].*;
        acc_row[i..][0..4].* = (v0 * wv0 + v1 * wv1) + (v2 * wv2 + v3 * wv3);
    }
    while (i < len) : (i += 1) {
        acc_row[i] = (r0[i] * w0 + r1[i] * w1) + (r2[i] * w2 + r3[i] * w3);
    }
}

fn accumulateVerticalAdd4(
    acc_row: []f32,
    r0: []const f32,
    r1: []const f32,
    r2: []const f32,
    r3: []const f32,
    w0: f32,
    w1: f32,
    w2: f32,
    w3: f32,
) void {
    const len = acc_row.len;
    const wv0: Vec4 = @splat(w0);
    const wv1: Vec4 = @splat(w1);
    const wv2: Vec4 = @splat(w2);
    const wv3: Vec4 = @splat(w3);
    var i: usize = 0;
    while (i + 16 <= len) : (i += 16) {
        inline for (0..4) |u| {
            const off = i + u * 4;
            const av: Vec4 = acc_row[off..][0..4].*;
            const v0: Vec4 = r0[off..][0..4].*;
            const v1: Vec4 = r1[off..][0..4].*;
            const v2: Vec4 = r2[off..][0..4].*;
            const v3: Vec4 = r3[off..][0..4].*;
            acc_row[off..][0..4].* = av + (v0 * wv0 + v1 * wv1) + (v2 * wv2 + v3 * wv3);
        }
    }
    while (i + 4 <= len) : (i += 4) {
        const av: Vec4 = acc_row[i..][0..4].*;
        const v0: Vec4 = r0[i..][0..4].*;
        const v1: Vec4 = r1[i..][0..4].*;
        const v2: Vec4 = r2[i..][0..4].*;
        const v3: Vec4 = r3[i..][0..4].*;
        acc_row[i..][0..4].* = av + (v0 * wv0 + v1 * wv1) + (v2 * wv2 + v3 * wv3);
    }
    while (i < len) : (i += 1) {
        acc_row[i] += (r0[i] * w0 + r1[i] * w1) + (r2[i] * w2 + r3[i] * w3);
    }
}

fn accumulateVerticalInit(acc_row: []f32, ring_row: []const f32, weight: f32) void {
    const len = acc_row.len;
    const w_vec: Vec4 = @splat(weight);
    var i: usize = 0;
    while (i + 16 <= len) : (i += 16) {
        inline for (0..4) |u| {
            const off = i + u * 4;
            const rv: Vec4 = ring_row[off..][0..4].*;
            acc_row[off..][0..4].* = rv * w_vec;
        }
    }
    while (i + 4 <= len) : (i += 4) {
        const rv: Vec4 = ring_row[i..][0..4].*;
        acc_row[i..][0..4].* = rv * w_vec;
    }
    while (i < len) : (i += 1) {
        acc_row[i] = ring_row[i] * weight;
    }
}

fn accumulateVerticalAdd(acc_row: []f32, ring_row: []const f32, weight: f32) void {
    const len = acc_row.len;
    const w_vec: Vec4 = @splat(weight);
    var i: usize = 0;
    while (i + 16 <= len) : (i += 16) {
        inline for (0..4) |u| {
            const off = i + u * 4;
            const rv: Vec4 = ring_row[off..][0..4].*;
            const av: Vec4 = acc_row[off..][0..4].*;
            acc_row[off..][0..4].* = av + rv * w_vec;
        }
    }
    while (i + 4 <= len) : (i += 4) {
        const rv: Vec4 = ring_row[i..][0..4].*;
        const av: Vec4 = acc_row[i..][0..4].*;
        acc_row[i..][0..4].* = av + rv * w_vec;
    }
    while (i < len) : (i += 1) {
        acc_row[i] += ring_row[i] * weight;
    }
}

fn finalizeRowNoAlpha(acc_row: []const f32, out_row: []u8) void {
    const len = acc_row.len;
    const zero_v: Vec4 = @splat(0.0);
    const max_v: Vec4 = @splat(255.0);
    const half_v: Vec4 = @splat(0.5);

    var i: usize = 0;
    while (i + 4 <= len) : (i += 4) {
        const v: Vec4 = acc_row[i..][0..4].*;
        const clamped = @min(@max(v, zero_v), max_v) + half_v;
        out_row[i] = @intFromFloat(clamped[0]);
        out_row[i + 1] = @intFromFloat(clamped[1]);
        out_row[i + 2] = @intFromFloat(clamped[2]);
        out_row[i + 3] = @intFromFloat(clamped[3]);
    }
    while (i < len) : (i += 1) {
        out_row[i] = clampU8(acc_row[i]);
    }
}

fn finalizeRowRgba(acc_row: []const f32, out_row: []u8) void {
    const len = acc_row.len;
    var x_off: usize = 0;
    while (x_off < len) : (x_off += 4) {
        const alpha_clamped = std.math.clamp(acc_row[x_off + 3], 0.0, 255.0);
        if (alpha_clamped > 1e-3) {
            const inv_a: Vec4 = @splat(255.0 / alpha_clamped);
            const px: Vec4 = acc_row[x_off..][0..4].*;
            const unprem = px * inv_a;
            out_row[x_off] = clampU8(unprem[0]);
            out_row[x_off + 1] = clampU8(unprem[1]);
            out_row[x_off + 2] = clampU8(unprem[2]);
            out_row[x_off + 3] = clampU8(alpha_clamped);
        } else {
            out_row[x_off] = 0;
            out_row[x_off + 1] = 0;
            out_row[x_off + 2] = 0;
            out_row[x_off + 3] = 0;
        }
    }
}

fn finalizeRowGa(acc_row: []const f32, out_row: []u8) void {
    const len = acc_row.len;
    var x_off: usize = 0;
    while (x_off < len) : (x_off += 2) {
        const alpha_clamped = std.math.clamp(acc_row[x_off + 1], 0.0, 255.0);
        if (alpha_clamped > 1e-3) {
            const inv_a = 255.0 / alpha_clamped;
            out_row[x_off] = clampU8(acc_row[x_off] * inv_a);
            out_row[x_off + 1] = clampU8(alpha_clamped);
        } else {
            out_row[x_off] = 0;
            out_row[x_off + 1] = 0;
        }
    }
}

/// Separable Lanczos-3 or Catmull-Rom bicubic resampler for 1, 2, 3, or 4
/// interleaved `u8` channels. Uses premultiplied alpha for 2- and 4-channel
/// inputs and a streaming horizontal row ring buffer to bound peak memory.
pub fn resizeImageU8(
    allocator: std.mem.Allocator,
    src: []const u8,
    src_w: u32,
    src_h: u32,
    dst: []u8,
    dst_w: u32,
    dst_h: u32,
    channels: u32,
    filter: Filter,
) ResizeError!void {
    if (src_w == 0 or src_h == 0 or dst_w == 0 or dst_h == 0) {
        return error.InvalidDimensions;
    }
    if (channels < 1 or channels > 4) {
        return error.UnsupportedChannels;
    }

    const src_w_u: usize = @intCast(src_w);
    const src_h_u: usize = @intCast(src_h);
    const dst_w_u: usize = @intCast(dst_w);
    const dst_h_u: usize = @intCast(dst_h);
    const ch_u: usize = @intCast(channels);

    const src_row_stride = std.math.mul(usize, src_w_u, ch_u) catch return error.Overflow;
    const src_needed = std.math.mul(usize, src_row_stride, src_h_u) catch return error.Overflow;
    const dst_row_stride = std.math.mul(usize, dst_w_u, ch_u) catch return error.Overflow;
    const dst_needed = std.math.mul(usize, dst_row_stride, dst_h_u) catch return error.Overflow;

    if (src.len < src_needed or dst.len < dst_needed) {
        return error.BufferTooSmall;
    }

    if (src_w == dst_w and src_h == dst_h) {
        @memcpy(dst[0..dst_needed], src[0..src_needed]);
        return;
    }

    var plan_x = try buildTapPlan(allocator, src_w, dst_w, filter);
    defer plan_x.deinit(allocator);
    var plan_y = try buildTapPlan(allocator, src_h, dst_h, filter);
    defer plan_y.deinit(allocator);

    const ring_rows: usize = @intCast(plan_y.max_count);
    const ring_len = std.math.mul(usize, ring_rows, dst_row_stride) catch return error.Overflow;
    const ring_buf = try allocator.alloc(f32, ring_len);
    defer allocator.free(ring_buf);

    const cached_row = try allocator.alloc(i32, ring_rows);
    defer allocator.free(cached_row);
    @memset(cached_row, -1);

    const acc_row = try allocator.alloc(f32, dst_row_stride);
    defer allocator.free(acc_row);

    for (0..dst_h_u) |y| {
        const start: usize = plan_y.starts[y];
        const count: usize = plan_y.counts[y];
        const w_off: usize = plan_y.offsets[y];

        for (0..count) |k| {
            const sy = start + k;
            const sy_i32: i32 = @intCast(sy);
            const slot = sy % ring_rows;
            if (cached_row[slot] != sy_i32) {
                const src_row = src[sy * src_row_stride .. (sy + 1) * src_row_stride];
                const ring_row = ring_buf[slot * dst_row_stride .. (slot + 1) * dst_row_stride];
                switch (channels) {
                    4 => computeHorizontalRowRgba(src_row, ring_row, dst_w_u, &plan_x),
                    3 => computeHorizontalRowRgb(src_row, ring_row, dst_w_u, &plan_x),
                    2 => computeHorizontalRowGa(src_row, ring_row, dst_w_u, &plan_x),
                    1 => computeHorizontalRowGray(src_row, ring_row, dst_w_u, &plan_x),
                    else => unreachable,
                }
                cached_row[slot] = sy_i32;
            }
        }

        var k: usize = 0;
        while (k + 4 <= count) : (k += 4) {
            const s0 = (start + k) % ring_rows;
            const s1 = (start + k + 1) % ring_rows;
            const s2 = (start + k + 2) % ring_rows;
            const s3 = (start + k + 3) % ring_rows;
            const r0 = ring_buf[s0 * dst_row_stride .. (s0 + 1) * dst_row_stride];
            const r1 = ring_buf[s1 * dst_row_stride .. (s1 + 1) * dst_row_stride];
            const r2 = ring_buf[s2 * dst_row_stride .. (s2 + 1) * dst_row_stride];
            const r3 = ring_buf[s3 * dst_row_stride .. (s3 + 1) * dst_row_stride];
            const w0 = plan_y.weights[w_off + k];
            const w1 = plan_y.weights[w_off + k + 1];
            const w2 = plan_y.weights[w_off + k + 2];
            const w3 = plan_y.weights[w_off + k + 3];
            if (k == 0) {
                accumulateVerticalInit4(acc_row, r0, r1, r2, r3, w0, w1, w2, w3);
            } else {
                accumulateVerticalAdd4(acc_row, r0, r1, r2, r3, w0, w1, w2, w3);
            }
        }
        while (k < count) : (k += 1) {
            const w = plan_y.weights[w_off + k];
            const slot = (start + k) % ring_rows;
            const ring_row = ring_buf[slot * dst_row_stride .. (slot + 1) * dst_row_stride];
            if (k == 0) {
                accumulateVerticalInit(acc_row, ring_row, w);
            } else {
                accumulateVerticalAdd(acc_row, ring_row, w);
            }
        }

        const out_row = dst[y * dst_row_stride .. (y + 1) * dst_row_stride];
        switch (channels) {
            4 => finalizeRowRgba(acc_row, out_row),
            2 => finalizeRowGa(acc_row, out_row),
            1, 3 => finalizeRowNoAlpha(acc_row, out_row),
            else => unreachable,
        }
    }
}

// ============================================================================
// Unit Tests
// ============================================================================

fn makeSolid(allocator: std.mem.Allocator, w: u32, h: u32, channels: u32, color: [4]u8) ![]u8 {
    const buf = try allocator.alloc(u8, @as(usize, w) * @as(usize, h) * @as(usize, channels));
    const px = @as(usize, w) * @as(usize, h);
    const ch: usize = @intCast(channels);
    for (0..px) |i| {
        for (0..ch) |c| {
            buf[i * ch + c] = color[c];
        }
    }
    return buf;
}

test "constant images stay constant across 1, 2, 3, 4 channels for lanczos3 and bicubic" {
    const testing = std.testing;
    const color = [4]u8{ 123, 45, 200, 180 };
    const filters = [_]Filter{ .lanczos3, .bicubic };
    const channels_list = [_]u32{ 1, 2, 3, 4 };

    for (filters) |filter| {
        for (channels_list) |ch| {
            const src = try makeSolid(testing.allocator, 32, 24, ch, color);
            defer testing.allocator.free(src);

            // Downscale
            const down = try testing.allocator.alloc(u8, 16 * 12 * ch);
            defer testing.allocator.free(down);
            try resizeImageU8(testing.allocator, src, 32, 24, down, 16, 12, ch, filter);
            for (0..16 * 12) |i| {
                for (0..ch) |c| {
                    const actual = down[i * ch + c];
                    const expected = color[c];
                    const diff = if (actual >= expected) actual - expected else expected - actual;
                    try testing.expect(diff <= 1);
                }
            }

            // Upscale
            const up = try testing.allocator.alloc(u8, 48 * 36 * ch);
            defer testing.allocator.free(up);
            try resizeImageU8(testing.allocator, src, 32, 24, up, 48, 36, ch, filter);
            for (0..48 * 36) |i| {
                for (0..ch) |c| {
                    const actual = up[i * ch + c];
                    const expected = color[c];
                    const diff = if (actual >= expected) actual - expected else expected - actual;
                    try testing.expect(diff <= 1);
                }
            }
        }
    }
}

test "identity dimensions copy bytes verbatim across 1, 2, 3, 4 channels" {
    const testing = std.testing;
    const filters = [_]Filter{ .lanczos3, .bicubic };
    const channels_list = [_]u32{ 1, 2, 3, 4 };

    for (filters) |filter| {
        for (channels_list) |ch| {
            const len = 11 * 7 * ch;
            const src = try testing.allocator.alloc(u8, len);
            defer testing.allocator.free(src);
            for (src, 0..) |*v, i| v.* = @truncate(i * 37 + 13);

            const dst = try testing.allocator.alloc(u8, len);
            defer testing.allocator.free(dst);
            @memset(dst, 0);

            try resizeImageU8(testing.allocator, src, 11, 7, dst, 11, 7, ch, filter);
            try testing.expectEqualSlices(u8, src, dst);
        }
    }
}

test "premultiplied alpha avoids dark fringe halos for 4-channel RGBA and 2-channel GA" {
    const testing = std.testing;
    const filters = [_]Filter{ .lanczos3, .bicubic };

    // 4-channel RGBA: left half opaque red (255,0,0,255), right half transparent black (0,0,0,0)
    const rgba_src = try testing.allocator.alloc(u8, 32 * 16 * 4);
    defer testing.allocator.free(rgba_src);
    @memset(rgba_src, 0);
    for (0..16) |y| {
        for (0..16) |x| {
            const off = (y * 32 + x) * 4;
            rgba_src[off] = 255;
            rgba_src[off + 3] = 255;
        }
    }
    const rgba_dst = try testing.allocator.alloc(u8, 16 * 8 * 4);
    defer testing.allocator.free(rgba_dst);

    for (filters) |filter| {
        try resizeImageU8(testing.allocator, rgba_src, 32, 16, rgba_dst, 16, 8, 4, filter);
        for (0..16) |x| {
            const off = (4 * 16 + x) * 4;
            if (rgba_dst[off + 3] >= 32) {
                try testing.expect(rgba_dst[off] >= 240);
            }
            if (rgba_dst[off + 3] == 0) {
                try testing.expectEqual(@as(u8, 0), rgba_dst[off]);
                try testing.expectEqual(@as(u8, 0), rgba_dst[off + 1]);
                try testing.expectEqual(@as(u8, 0), rgba_dst[off + 2]);
            }
        }
    }

    // 2-channel GA: left half opaque white (255,255), right half transparent black (0,0)
    const ga_src = try testing.allocator.alloc(u8, 32 * 16 * 2);
    defer testing.allocator.free(ga_src);
    @memset(ga_src, 0);
    for (0..16) |y| {
        for (0..16) |x| {
            const off = (y * 32 + x) * 2;
            ga_src[off] = 255;
            ga_src[off + 1] = 255;
        }
    }
    const ga_dst = try testing.allocator.alloc(u8, 16 * 8 * 2);
    defer testing.allocator.free(ga_dst);

    for (filters) |filter| {
        try resizeImageU8(testing.allocator, ga_src, 32, 16, ga_dst, 16, 8, 2, filter);
        for (0..16) |x| {
            const off = (4 * 16 + x) * 2;
            if (ga_dst[off + 1] >= 32) {
                try testing.expect(ga_dst[off] >= 240);
            }
            if (ga_dst[off + 1] == 0) {
                try testing.expectEqual(@as(u8, 0), ga_dst[off]);
            }
        }
    }
}

test "downscaling, upscaling, and mixed aspect ratios succeed cleanly" {
    const testing = std.testing;
    const shapes = [_][4]u32{
        .{ 37, 29, 17, 13 }, // downscale
        .{ 13, 11, 29, 23 }, // upscale
        .{ 64, 64, 5, 5 }, // high downscale ratio
        .{ 31, 19, 11, 27 }, // downscale X, upscale Y
        .{ 1, 1, 7, 5 }, // 1x1 upscale
        .{ 7, 5, 1, 1 }, // downscale to 1x1
    };
    const filters = [_]Filter{ .lanczos3, .bicubic };
    const channels_list = [_]u32{ 1, 2, 3, 4 };

    for (filters) |filter| {
        for (channels_list) |ch| {
            for (shapes) |s| {
                const src = try testing.allocator.alloc(u8, @as(usize, s[0]) * @as(usize, s[1]) * ch);
                defer testing.allocator.free(src);
                for (src, 0..) |*v, i| v.* = @truncate((i * 73 + 19) % 256);

                const dst = try testing.allocator.alloc(u8, @as(usize, s[2]) * @as(usize, s[3]) * ch);
                defer testing.allocator.free(dst);
                try resizeImageU8(testing.allocator, src, s[0], s[1], dst, s[2], s[3], ch, filter);
            }
        }
    }
}

test "validation rejects invalid dimensions, channels, and short buffers" {
    const testing = std.testing;
    const src = [_]u8{ 1, 2, 3, 4 };
    var dst = [_]u8{ 0, 0, 0, 0 };

    try testing.expectError(error.InvalidDimensions, resizeImageU8(testing.allocator, &src, 0, 1, &dst, 1, 1, 4, .lanczos3));
    try testing.expectError(error.InvalidDimensions, resizeImageU8(testing.allocator, &src, 1, 1, &dst, 0, 1, 4, .lanczos3));
    try testing.expectError(error.UnsupportedChannels, resizeImageU8(testing.allocator, &src, 1, 1, &dst, 1, 1, 0, .lanczos3));
    try testing.expectError(error.UnsupportedChannels, resizeImageU8(testing.allocator, &src, 1, 1, &dst, 1, 1, 5, .lanczos3));
    try testing.expectError(error.BufferTooSmall, resizeImageU8(testing.allocator, src[0..3], 1, 1, &dst, 1, 1, 4, .lanczos3));
    try testing.expectError(error.BufferTooSmall, resizeImageU8(testing.allocator, &src, 1, 1, dst[0..3], 1, 1, 4, .lanczos3));
}

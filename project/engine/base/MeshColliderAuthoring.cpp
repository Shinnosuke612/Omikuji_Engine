// 役割: 描画用CPU頂点の平面被覆から、手で調整できる静的OBBの候補を作り、安全に一括反映する。
#include "MeshColliderAuthoring.h"
#include "../3d/Model.h"
#include "../collision/OBBCollider.h"
#include "../collision/SphereCollider.h"
#include "../scene/SceneCatalog.h"
#include "../scene/SceneTransformResolver.h"
#include "../utility/EditableResourcePath.h"
#include "../utility/StringUtility.h"
#include "../../externals/nlohmann/json.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <limits>
#include <map>
#include <optional>
#include <tuple>
#include <unordered_set>

namespace MeshColliderAuthoring {
namespace {
using Point = std::array<double, 3>;
using Triangle = std::array<Point, 3>;
constexpr double epsilon = 0.00001; // モデルの各軸長で正規化した座標。
constexpr size_t boxLimit = 12;
constexpr size_t workLimit = 20'000'000;
constexpr size_t rectLimit = 8192;
constexpr double detailDepth = .025; // 従来の近接帯は装飾を調べる範囲にだけ使い、面を合成しない。
const SceneComponent* Find(const SceneEntity& e, const char* type) {
	for (const auto& c : e.components) {
		if (c.type == type) {
			return &c;
		}
	}
	return nullptr;
}
bool Linked(const SceneEntity& e) {
	return !e.prefabLinks.empty() || e.prefabInstanceRootId || !e.prefabAssetId.empty() ||
	       !e.prefabSourcePath.empty();
}
bool StaticBasis(const Matrix4x4& m) {
	Point length{};
	for (int i = 0; i < 3; ++i) {
		for (int j = 0; j < 4; ++j) {
			if (!std::isfinite(m.m[j][i])) {
				return false;
			}
		}
		length[i] = std::hypot(m.m[i][0], m.m[i][1], m.m[i][2]);
		if (length[i] <= 1e-7) {
			return false;
		}
		for (int j = 0; j < i; ++j) {
			const double dot =
			    double(m.m[i][0]) * m.m[j][0] + double(m.m[i][1]) * m.m[j][1] + double(m.m[i][2]) * m.m[j][2];
			if (std::abs(dot) > 0.0001 * length[i] * length[j]) {
				return false;
			}
		}
	}
	const float determinant = Determinant(m);
	return std::isfinite(determinant) && determinant > 0;
}
struct Face {
	Triangle p;
	double plane;
	int outward;
};
struct Rect {
	double l, r, b, t;
};
struct Span {
	double l0, l1, r0, r1;
};

// 頂点をまたがない高さ帯では三角形の左右端は一次関数。両端で接する区間のみを
// 結合し、帯全体が被覆される内接矩形を残す。壁の開口や屋根の中庭を跨がない。
std::pair<double, double> Cut(const Triangle& tri, int u, int v, double y) {
	double left = 2, right = -1;
	for (int i = 0; i < 3; ++i) {
		const auto& a = tri[i];
		const auto& b = tri[(i + 1) % 3];
		if (a[v] == b[v] || y < (std::min)(a[v], b[v]) || y > (std::max)(a[v], b[v])) {
			continue;
		}
		const auto x = a[u] + (b[u] - a[u]) * ((y - a[v]) / (b[v] - a[v]));
		left = (std::min)(left, x);
		right = (std::max)(right, x);
	}
	return {left, right};
}
bool Rectangles(const std::vector<Face>& faces, size_t first, size_t end, int axis,
                std::vector<Rect>& rectangles, std::vector<Rect>& uncertain, size_t& budget) {
	const int u = (axis + 1) % 3, v = (axis + 2) % 3;
	std::vector<double> cuts;
	for (size_t i = first; i < end; ++i) {
		for (const auto& p : faces[i].p) {
			cuts.push_back(p[v]);
		}
	}
	std::sort(cuts.begin(), cuts.end());
	cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());
	if (cuts.size() > 4096 || cuts.size() * double(end - first) > budget) return false;
	budget -= cuts.size() * (end - first);
	for (size_t k = 1; k < cuts.size(); ++k) {
		const double bottom = cuts[k - 1], top = cuts[k];
		if (top - bottom <= epsilon) {
			continue;
		}
		std::vector<Span> spans;
		for (size_t i = first; i < end; ++i) {
			const auto& t = faces[i].p;
			const auto mid = Cut(t, u, v, (bottom + top) * .5);
			if (mid.first >= mid.second) {
				continue;
			}
			const auto a = Cut(t, u, v, bottom), b = Cut(t, u, v, top);
			spans.push_back({a.first, b.first, a.second, b.second});
		}
		std::sort(spans.begin(), spans.end(),
		          [](const Span& a, const Span& b) { return a.l0 + a.l1 < b.l0 + b.l1; });
		for (size_t i = 0; i < spans.size();) {
			auto merged = spans[i++];
			bool crossed = false;
			while (i < spans.size() && spans[i].l0 <= merged.r0 + epsilon && spans[i].l1 <= merged.r1 + epsilon) {
				const auto& s = spans[i++];
				// 境界線が帯の途中で交差すると両端の外接幅を内接幅としては使えない。
				const auto crosses = [](double a, double b) {
					return (a < -epsilon && b > epsilon) || (a > epsilon && b < -epsilon);
				};
				crossed |= crosses(s.l0 - merged.l0, s.l1 - merged.l1) || crosses(s.r0 - merged.r0, s.r1 - merged.r1);
				merged.l0 = (std::min)(merged.l0, s.l0);
				merged.l1 = (std::min)(merged.l1, s.l1);
				merged.r0 = (std::max)(merged.r0, s.r0);
				merged.r1 = (std::max)(merged.r1, s.r1);
			}
			if (crossed || std::abs(merged.l0 - merged.l1) > epsilon || std::abs(merged.r0 - merged.r1) > epsilon) {
				uncertain.push_back({(std::min)(merged.l0, merged.l1), (std::max)(merged.r0, merged.r1), bottom, top});
				if (uncertain.size() > rectLimit) return false;
				if (crossed) continue;
			}
			const double l = (std::max)(merged.l0, merged.l1), r = (std::min)(merged.r0, merged.r1);
			if (r - l <= epsilon) {
				continue;
			}
			auto prev = std::find_if(rectangles.rbegin(), rectangles.rend(), [&](const Rect& box) {
				return std::abs(box.t - bottom) <= epsilon && std::abs(box.l - l) <= epsilon &&
				       std::abs(box.r - r) <= epsilon;
			});
			if (prev != rectangles.rend()) {
				prev->t = top;
			} else {
				rectangles.push_back({l, r, bottom, top});
			}
			if (rectangles.size() > rectLimit) {
				return false;
			}
		}
	}
	return true;
}
Vector3 Vec(const Point& p) { return {float(p[0]), float(p[1]), float(p[2])}; }
// 同じ壁に窓枠の細い張り出しがあると帯の左右端が頻繁に変わる。
// 被覆セルだけの最大矩形を取り出し、残りから繰り返す。空のセルを跨ぐ箱は生成しない。
Issue PackSurface(std::vector<Rect>& rects, size_t remaining, std::optional<Rect>& missing, size_t& budget) {
	std::vector<int> x, y;
	const auto grid = [](double p) { return static_cast<int>(std::lround(p / epsilon)); };
	for (const auto& r : rects) {
		x.push_back(grid(r.l));
		x.push_back(grid(r.r));
		y.push_back(grid(r.b));
		y.push_back(grid(r.t));
	}
	for (auto* axis : {&x, &y}) {
		std::sort(axis->begin(), axis->end());
		axis->erase(std::unique(axis->begin(), axis->end()), axis->end());
	}
	if (x.size() < 2 || y.size() < 2 || x.size() * y.size() > 500'000) {
		missing = rects.front();
		rects.clear();
		return Issue::WorkLimit;
	}
	const size_t cols = x.size(), rows = y.size();
	std::vector<int> cells(cols * rows);
	for (const auto& r : rects) {
		auto index = [&](const std::vector<int>& axis, double p) {
			return std::lower_bound(axis.begin(), axis.end(), grid(p)) - axis.begin();
		};
		const auto l = index(x, r.l), right = index(x, r.r), b = index(y, r.b), top = index(y, r.t);
		++cells[b * cols + l];
		--cells[b * cols + right];
		--cells[top * cols + l];
		++cells[top * cols + right];
	}
	for (size_t k = 0; k < rows; ++k) {
		for (size_t i = 0; i < cols; ++i) {
			auto& value = cells[k * cols + i];
			if (k) {
				value += cells[(k - 1) * cols + i];
			}
			if (i) {
				value += cells[k * cols + i - 1];
			}
			if (i && k) {
				value -= cells[(k - 1) * cols + i - 1];
			}
		}
	}
	rects.clear();
	for (;;) {
		if (cols * rows > budget) return Issue::WorkLimit;
		budget -= cols * rows;
		double best = 0;
		size_t left = 0, right = 0, bottom = 0, top = 0;
		std::vector<size_t> starts(cols);
		for (size_t k = 0; k + 1 < rows; ++k) {
			std::vector<std::pair<size_t, size_t>> stack;
			for (size_t i = 0; i < cols; ++i) {
				const bool covered = i + 1 < cols && cells[k * cols + i] > 0;
				if (!covered) {
					starts[i] = k + 1;
				}
				size_t from = i;
				while (!stack.empty() && stack.back().second < starts[i]) {
					const auto [first, base] = stack.back();
					stack.pop_back();
					const double area = double(x[i] - x[first]) * (y[k + 1] - y[base]) * epsilon * epsilon;
					if (area > best) {
						best = area;
						left = first;
						right = i;
						bottom = base;
						top = k + 1;
					}
					from = first;
				}
				if (covered && (stack.empty() || stack.back().second != starts[i])) {
					stack.emplace_back(from, starts[i]);
				}
			}
		}
		if (best == 0) return Issue::None;
		const Rect next{x[left] * epsilon, x[right] * epsilon, y[bottom] * epsilon, y[top] * epsilon};
		if (rects.size() >= remaining) {
			missing = next;
			return Issue::TooManyBoxes;
		}
		rects.push_back(next);
		for (size_t k = bottom; k < top; ++k) {
			for (size_t i = left; i < right; ++i) {
				cells[k * cols + i] = 0;
			}
		}
	}
}
Point ToPoint(Vector3 p) { return {p.x, p.y, p.z}; }
Vector3 TransformPoint(Vector3 p, const Matrix4x4& m) {
	return {p.x * m.m[0][0] + p.y * m.m[1][0] + p.z * m.m[2][0] + m.m[3][0],
	        p.x * m.m[0][1] + p.y * m.m[1][1] + p.z * m.m[2][1] + m.m[3][1],
	        p.x * m.m[0][2] + p.y * m.m[1][2] + p.z * m.m[2][2] + m.m[3][2]};
}
// 面の差集合は開口の抽出、外側からの遮蔽、旧面を覆ったかの照合で共用する。
// 座標の継ぎ目を除き、残片の面積による打ち切りは行わない。
bool Subtract(std::vector<Rect>& rects, Rect cut, double tolerance, size_t& budget) {
	if (rects.size() > budget) return false;
	budget -= rects.size();
	std::vector<Rect> result;
	for (const auto& r : rects) {
		const Rect overlap{(std::max)(r.l, cut.l), (std::min)(r.r, cut.r),
		                   (std::max)(r.b, cut.b), (std::min)(r.t, cut.t)};
		if (overlap.r <= overlap.l || overlap.t <= overlap.b) {
			result.push_back(r);
			if (result.size() > rectLimit) return false;
			continue;
		}
		if (overlap.l - r.l > tolerance) result.push_back({r.l, overlap.l, r.b, r.t});
		if (r.r - overlap.r > tolerance) result.push_back({overlap.r, r.r, r.b, r.t});
		if (overlap.b - r.b > tolerance) result.push_back({overlap.l, overlap.r, r.b, overlap.b});
		if (r.t - overlap.t > tolerance) result.push_back({overlap.l, overlap.r, overlap.t, r.t});
		if (result.size() > rectLimit) return false;
	}
	rects.swap(result);
	return true;
}
bool Overlap(Rect a, Rect b, double margin) {
	return (std::min)(a.r, b.r) - (std::max)(a.l, b.l) > margin &&
	       (std::min)(a.t, b.t) - (std::max)(a.b, b.b) > margin;
}
std::pair<double, double> IntervalAlong(Rect r, int normal, int axis) {
	return (normal + 1) % 3 == axis ? std::pair{r.l, r.r} : std::pair{r.b, r.t};
}
Rect Projection(const Box& box, int axis) {
	const auto c = ToPoint(box.center), h = ToPoint(box.half);
	const int u = (axis + 1) % 3, v = (axis + 2) % 3;
	return {c[u] - h[u], c[u] + h[u], c[v] - h[v], c[v] + h[v]};
}
struct Surface {
	int axis, outward;
	double plane;
	std::vector<Rect> patches;
};
struct Fragment {
	int axis, outward;
	double low, high;
	Rect bounds;
};
struct Geometry {
	std::vector<Box> boxes, openings, missing;
	std::vector<SurfaceIssue> issues;
};
struct ModelSpace {
	Point origin, extent;
	Box Bounds(int axis, int outward, Rect r, double low, double high) const {
		const int u = (axis + 1) % 3, v = (axis + 2) % 3;
		Point center{}, half{};
		center[u] = origin[u] + (r.l + r.r) * .5 * extent[u];
		center[v] = origin[v] + (r.b + r.t) * .5 * extent[v];
		center[axis] = origin[axis] + (low + high) * .5 * extent[axis];
		half[u] = (r.r - r.l) * .5 * extent[u];
		half[v] = (r.t - r.b) * .5 * extent[v];
		half[axis] = (high - low) * .5 * extent[axis];
		return {Vec(center), Vec(half), axis, outward};
	}
};

// 水平面の端が母面と張り出しの間まで来る場合、段差の縁を装飾として落とさない。
// 水平面の投影座標は Z, X。面の一覧は軸、向き、高さの順に並んでいる。
bool MeetsSupport(const Fragment& f, double plane, const std::vector<Surface>& surfaces, size_t& budget) {
	const auto& r = f.bounds;
	const double bottom = f.axis == 0 ? r.l : r.b, top = f.axis == 0 ? r.r : r.t;
	const double low = (std::min)(f.low, plane), high = (std::max)(f.high, plane);
	const Rect footprint = f.axis == 0 ? Rect{r.b, r.t, low, high} : Rect{low, high, r.l, r.r};
	const auto key = std::make_tuple(1, 1, bottom - epsilon);
	auto it = std::lower_bound(surfaces.begin(), surfaces.end(), key,
		[](const Surface& s, const auto& value) { return std::tie(s.axis, s.outward, s.plane) < value; });
	for (; it != surfaces.end() && it->axis == 1 && it->plane <= top + epsilon; ++it) {
		for (const auto& patch : it->patches) {
			if (!budget) return true;
			--budget;
			if (Overlap(footprint, patch, -epsilon)) return true;
		}
	}
	return false;
}

// 張り出しは、同じ向きの連続した母面の内部に投影全体が入る場合だけ省く。
// ドアの縁、屋根の端、単独の斜面や奥行きの異なる矩形の和は母面としない。
bool Backed(const Fragment& fragment, const std::vector<Surface>& surfaces, size_t& budget) {
	// Generateの軸・向き・奥行き順を利用し、離れた窓枠まで全探索しない。
	const double first = fragment.high - detailDepth, last = fragment.low + detailDepth;
	if (last < first) return false;
	auto it = std::lower_bound(surfaces.begin(), surfaces.end(), std::tie(fragment.axis, fragment.outward, first),
		[](const Surface& s, const auto& key) { return std::tie(s.axis, s.outward, s.plane) < key; });
	for (; it != surfaces.end(); ++it) {
		const auto& surface = *it;
		if (surface.axis != fragment.axis || surface.outward != fragment.outward || surface.plane > last) break;
		if (!budget) return false;
		--budget;
		// 同じ平面上の残片を自分自身で裏付けたり、母面を貫く斜面を落としたりしない。
		if (surface.plane > fragment.low + epsilon && surface.plane < fragment.high - epsilon) continue;
		if (std::abs(surface.plane - fragment.low) <= epsilon && std::abs(surface.plane - fragment.high) <= epsilon)
			continue;
		const auto& r = fragment.bounds;
		// 同一平面内の帯の継ぎ目は許し、開口の縁と接する場合は余白まで覆えないため残す。
		const Rect padded{r.l - epsilon, r.r + epsilon, r.b - epsilon, r.t + epsilon};
		std::vector<Rect> needed{padded};
		for (const auto& backing : surface.patches) {
			if (!budget) return false;
			--budget;
			if (!Overlap(padded, backing, 0)) continue;
			if (!Subtract(needed, backing, 0, budget)) { budget = 0; return false; }
			if (needed.empty()) break;
		}
		if (needed.empty() && !MeetsSupport(fragment, surface.plane, surfaces, budget)) return true;
	}
	return false;
}

Issue Exterior(const ModelSpace& space, std::vector<Surface>& surfaces, const std::vector<Fragment>& fragments,
               Geometry& geometry, size_t& budget) {
	Issue issue = Issue::None;
	const auto report = [&](Issue why, const Box& bounds) {
		if (issue == Issue::None) issue = why;
		// 大量の残片があっても、別の保留理由の位置をプレビュー上限で失わない。
		const auto sameReason = [why](const SurfaceIssue& item) { return item.reason == why; };
		if (std::none_of(geometry.issues.begin(), geometry.issues.end(), sameReason))
			geometry.issues.push_back({why, bounds});
		if (geometry.missing.size() < rectLimit) geometry.missing.push_back(bounds);
	};
	// 厚みの小さな装飾を母面から切り抜いてしまわないように、背後を先に調べる。
	for (auto& s : surfaces) {
		if (s.axis == 1) continue;
		const auto sample = s.patches.front(); // 全て装飾だった場合も上限到達位置を示せるようにする。
		std::erase_if(s.patches, [&](Rect r) {
			return Backed({s.axis, s.outward, s.plane, s.plane, r}, surfaces, budget);
		});
		if (!budget) {
			report(Issue::WorkLimit, space.Bounds(s.axis, s.outward, sample, s.plane, s.plane));
			return Issue::WorkLimit;
		}
	}
	// 診断用にも主要面を先に確保する。12箱を超えた場合は表示対象だけを絞り、適用は必ず保留する。
	std::vector<std::pair<double, const Surface*>> order;
	for (const auto& s : surfaces) {
		if (s.patches.empty() || (s.axis == 1 && s.outward < 0)) continue;
		double area = 0;
		for (const auto& r : s.patches) area += (r.r - r.l) * (r.t - r.b);
		order.emplace_back(area, &s);
	}
	std::stable_sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
	std::vector<double> areas;
	std::array<std::map<double, std::vector<Rect>>, 3> exposed;
	for (const auto& entry : order) {
		const auto& s = *entry.second;
		const auto workExceeded = [&]() {
			report(Issue::WorkLimit, space.Bounds(s.axis, s.outward, s.patches.front(), s.plane, s.plane));
			return Issue::WorkLimit;
		};
		auto visible = s.patches;
		// より手前の実面だけを差し引く。下面は上空を遮るが、屋根候補にはならない。
		for (const auto& front : surfaces) {
			if (visible.empty()) break;
			if (!budget) return workExceeded();
			--budget;
			if (s.axis != front.axis) continue;
			const double gap = (front.plane - s.plane) * s.outward;
			if (gap <= epsilon) continue;
			for (const auto& r : front.patches) {
				if (!Subtract(visible, r, epsilon, budget)) return workExceeded();
				if (visible.empty()) break;
			}
		}
		if (visible.empty()) continue;
		// 両面を持つ板では、反対側からも実際に見えた範囲だけ重複を除く。
		// 同じ深さに裏面があるだけでは、遠い壁に隠れた側が外壁を消してしまう。
		auto& recorded = exposed[s.axis];
		for (auto it = recorded.lower_bound(s.plane - epsilon); it != recorded.end() && it->first <= s.plane + epsilon; ++it) {
			for (const auto& r : it->second) {
				if (!Subtract(visible, r, epsilon, budget)) return workExceeded();
				if (visible.empty()) break;
			}
		}
		if (visible.empty()) continue;
		recorded.emplace(s.plane, visible);
		auto extent = visible.front();
		for (const auto& r : visible) {
			extent.l = (std::min)(extent.l, r.l); extent.r = (std::max)(extent.r, r.r);
			extent.b = (std::min)(extent.b, r.b); extent.t = (std::max)(extent.t, r.t);
		}
		std::vector<Rect> voids{extent};
		for (const auto& r : s.patches) {
			if (!Subtract(voids, r, epsilon, budget)) return workExceeded();
			if (voids.empty()) break;
		}
		for (const auto& r : voids) {
			if (geometry.openings.size() >= rectLimit) return workExceeded();
			geometry.openings.push_back(space.Bounds(s.axis, s.outward, r, s.plane, s.plane));
		}
		std::optional<Rect> remainder;
		const auto packed = PackSurface(visible, boxLimit, remainder, budget);
		if (packed != Issue::None) {
			report(packed, space.Bounds(s.axis, s.outward, remainder.value_or(extent), s.plane, s.plane));
			if (packed == Issue::WorkLimit) return packed;
		}
		for (const auto& r : visible) {
			// 外壁の外端と屋根上端を元の面に合わせる。奥の別平面を越えて厚くしない。
			double depth = (std::max)(.002 / space.extent[s.axis], .006);
			for (const auto& other : surfaces) {
				if (!budget) return workExceeded();
				--budget;
				if (other.axis != s.axis) {
					// 直交する面が途中で途切れる位置も、通路の縁や段差の可能性がある。
					// 並行な裏面がない板でも、その縁より奥へ厚みを伸ばさない。
					const auto [low, high] = IntervalAlong(r, s.axis, other.axis);
					if (other.plane < low - epsilon || other.plane > high + epsilon) continue;
					const int shared = 3 - s.axis - other.axis;
					const auto [a, b] = IntervalAlong(r, s.axis, shared);
					for (const auto& part : other.patches) {
						if (!budget) return workExceeded();
						--budget;
						const auto [c, d] = IntervalAlong(part, other.axis, shared);
						if ((std::min)(b, d) - (std::max)(a, c) <= epsilon) continue;
						const auto [start, end] = IntervalAlong(part, other.axis, s.axis);
						for (double edge : {start, end}) {
							const double distance = (s.plane - edge) * s.outward;
							if (distance > epsilon && distance < depth) depth = distance;
						}
					}
					continue;
				}
				const double gap = (s.plane - other.plane) * s.outward;
				if (gap <= epsilon || gap >= depth) continue;
				for (const auto& part : other.patches) {
					if (!budget) return workExceeded();
					--budget;
					if (Overlap(part, r, epsilon)) { depth = gap; break; }
				}
			}
			const auto box = space.Bounds(s.axis, s.outward, r, s.plane - (s.outward > 0 ? depth : 0),
			                              s.plane + (s.outward < 0 ? depth : 0));
			if ((std::min)({box.half.x, box.half.y, box.half.z}) < .001f) {
				report(Issue::ThinSurface, box);
				continue;
			}
			// 薄い板の表裏から同じ実体を得たとき、二重の子を作らない。
			if (std::any_of(geometry.boxes.begin(), geometry.boxes.end(), [&](const Box& prior) {
				return prior.axis == box.axis && prior.outward != box.outward &&
				       ToPoint(prior.center) == ToPoint(box.center) && ToPoint(prior.half) == ToPoint(box.half);
			})) continue;
			const double area = (r.r - r.l) * (r.t - r.b);
			if (areas.size() < boxLimit) {
				areas.push_back(area);
				geometry.boxes.push_back(box);
			} else {
				auto least = std::min_element(areas.begin(), areas.end());
				auto& prior = geometry.boxes[least - areas.begin()];
				report(Issue::TooManyBoxes, area > *least ? prior : box);
				if (area > *least) { *least = area; prior = box; }
			}
		}
	}
	// 未分類の斜面も保留箇所として残す。斜面総量では途中の外壁・支持候補を捨てない。
	for (const auto& f : fragments) {
		if (f.axis != 1 && Backed(f, surfaces, budget)) continue;
		const auto bounds = space.Bounds(f.axis, f.outward, f.bounds, f.low, f.high);
		if (!budget) { report(Issue::WorkLimit, bounds); return Issue::WorkLimit; }
		report(f.high - f.low > epsilon ? Issue::ObliqueSurface : Issue::UncoveredSurface, bounds);
	}
	if (geometry.boxes.empty() && issue == Issue::None) return Issue::UnsupportedGeometry;
	return issue;
}

Issue Generate(const Model::ModelData& mesh, Geometry& geometry) {
	if (mesh.hasSkinning || mesh.indices.empty() || mesh.indices.size() % 3 || mesh.indices.size() > 3'000'000) {
		return Issue::UnsupportedGeometry;
	}
	std::vector<Point> points;
	Point lo{INFINITY, INFINITY, INFINITY}, hi{-INFINITY, -INFINITY, -INFINITY}, extent{};
	for (const auto& vertex : mesh.vertices) {
		const auto& q = vertex.position;
		auto p = ToPoint(TransformPoint({q.x, q.y, q.z}, mesh.rootNode.localMatrix));
		for (int a = 0; a < 3; ++a) {
			if (!std::isfinite(p[a])) {
				return Issue::UnsupportedGeometry;
			}
			lo[a] = (std::min)(lo[a], p[a]);
			hi[a] = (std::max)(hi[a], p[a]);
		}
		points.push_back(p);
	}
	int flatAxis = -1;
	for (int a = 0; a < 3; ++a) {
		extent[a] = hi[a] - lo[a];
		if (!std::isfinite(extent[a])) {
			return Issue::UnsupportedGeometry;
		}
		if (extent[a] <= 1e-7) {
			if (flatAxis >= 0) {
				return Issue::UnsupportedGeometry;
			}
			flatAxis = a;
		}
	}
	// 単一平面にも薄い箱を作る。線・点は上の二軸退化で除外する。
	if (flatAxis >= 0) {
		extent[flatAxis] = (std::min)(extent[(flatAxis + 1) % 3], extent[(flatAxis + 2) % 3]);
	}
	for (auto& p : points) {
		for (int a = 0; a < 3; ++a) {
			p[a] = std::round((p[a] - lo[a]) / extent[a] / epsilon) * epsilon;
		}
	}
	std::array<std::vector<Face>, 3> planes;
	std::vector<Fragment> fragments;
	std::vector<Surface> surfaces;
	size_t budget = workLimit;
	for (size_t i = 0; i < mesh.indices.size(); i += 3) {
		Triangle t;
		for (int k = 0; k < 3; ++k) {
			if (mesh.indices[i + k] >= points.size()) return Issue::UnsupportedGeometry;
			t[k] = points[mesh.indices[i + k]];
		}
		// ModelでX反転と面順の補正が済んでいる。下面を支持面にしないため符号も保存する。
		int axis = 0;
		double component = 0;
		for (int a = 0; a < 3; ++a) {
			const int u = (a + 1) % 3, v = (a + 2) % 3;
			const double cross = (t[1][u] - t[0][u]) * (t[2][v] - t[0][v]) -
			                     (t[1][v] - t[0][v]) * (t[2][u] - t[0][u]);
			if (std::abs(cross) > std::abs(component)) { component = cross; axis = a; }
		}
		if (std::abs(component) <= 2e-12) continue;
		const int outward = component > 0 ? 1 : -1;
		const auto minCoord = [&](int a) { return (std::min)({t[0][a], t[1][a], t[2][a]}); };
		const auto maxCoord = [&](int a) { return (std::max)({t[0][a], t[1][a], t[2][a]}); };
		const double low = minCoord(axis), high = maxCoord(axis);
		if (high - low <= epsilon) {
			planes[axis].push_back({t, low, outward});
		} else {
			const int u = (axis + 1) % 3, v = (axis + 2) % 3;
			fragments.push_back({axis, outward, low, high, {minCoord(u), maxCoord(u), minCoord(v), maxCoord(v)}});
		}
	}
	for (int a = 0; a < 3; ++a) {
		auto& faces = planes[a];
		std::sort(faces.begin(), faces.end(), [](const Face& l, const Face& r) {
			return std::tie(l.outward, l.plane) < std::tie(r.outward, r.plane);
		});
		for (size_t first = 0; first < faces.size();) {
			const auto& face = faces[first];
			size_t end = first + 1;
			while (end < faces.size() && faces[end].outward == face.outward && faces[end].plane - face.plane <= epsilon) ++end;
			Surface surface{a, face.outward, face.plane, {}};
			std::vector<Rect> uncertain;
			if (!Rectangles(faces, first, end, a, surface.patches, uncertain, budget)) {
				const int u = (a + 1) % 3, v = (a + 2) % 3;
				Rect bounds{1, 0, 1, 0};
				for (size_t j = first; j < end; ++j) for (const auto& p : faces[j].p) {
					bounds.l = (std::min)(bounds.l, p[u]); bounds.r = (std::max)(bounds.r, p[u]);
					bounds.b = (std::min)(bounds.b, p[v]); bounds.t = (std::max)(bounds.t, p[v]);
				}
				geometry.missing.push_back(ModelSpace{lo, extent}.Bounds(a, face.outward, bounds, face.plane, face.plane));
				return Issue::WorkLimit;
			}
			for (const Rect& r : uncertain) fragments.push_back({a, face.outward, face.plane, face.plane, r});
			if (!surface.patches.empty()) surfaces.push_back(std::move(surface));
			first = end;
		}
	}
	return Exterior({lo, extent}, surfaces, fragments, geometry, budget);
}

bool IsOrdinaryModel(const SceneEntity& e) {
	for (const auto& c : e.components) {
		if (c.type != "MeshRenderer" && c.type != "OBBCollider") {
			return false;
		}
	}
	return true;
}
bool GuardedBranch(const SceneDocument& doc, const SceneEntity& entity, Issue& issue) {
	auto* e = &entity;
	for (size_t i = 0; e && i <= doc.GetEntities().size(); ++i) {
		if (Linked(*e)) {
			issue = Issue::Prefab;
			return true;
		}
		if (e->locked || e->runtimeOnly) {
			issue = Issue::Locked;
			return true;
		}
		if (Find(*e, "PhysicsBody") || Find(*e, "HitBox") || Find(*e, "HurtBox") || Find(*e, "PrefabAnimator") ||
		    Find(*e, "Animator")) {
			issue = Issue::Special;
			return true;
		}
		if (e->transform.scale.x <= 0 || e->transform.scale.y <= 0 || e->transform.scale.z <= 0) {
			issue = Issue::InvalidTransform;
			return true;
		}
		if (!e->parentId) {
			return false;
		}
		e = doc.FindEntity(e->parentId);
	}
	issue = Issue::InvalidTransform;
	return true;
}
// 子Colliderの8隅を親空間へ戻す。回転済みの手作り箱との重複は外接範囲で保守的に判定する。
bool ExistingBox(const SceneDocument& doc, const SceneEntity& owner, const SceneEntity& e, const SceneComponent& c,
                 Box& result, bool& aligned) {
	const auto world = SceneTransformResolver::ResolveSceneWorldMatrix(doc, e);
	const auto inverse = Inverse(SceneTransformResolver::ResolveSceneWorldMatrix(doc, owner));
	OBBCollider box;
	SphereCollider sphere;
	Collider& shape = (c.type == "SphereCollider" || c.colliderShape == "Sphere") ? static_cast<Collider&>(sphere)
	                                                                              : static_cast<Collider&>(box);
	shape.SetWorldMatrix(&world);
	shape.SetOffset(c.colliderOffset);
	auto size = ToPoint(c.colliderSizeMultiplier);
	for (auto& h : size) {
		h = (std::max)(std::abs(h), .001);
	}
	box.SetHalfSize(Vec(size));
	box.SetLocalAxisRotation(c.hitGeometryBoxRotation);
	sphere.SetRadius((std::max)(.001f, c.colliderSphereRadius));
	ColliderSweepShape sweep;
	if (!CaptureColliderSweepShape(shape, sweep)) {
		return false;
	}
	aligned = sweep.type == Collider::Type::OBB;
	// 逆変換後の各軸が親の一軸だけに沿う場合に限り、外接箱を面被覆の証明にも使う。
	for (int j = 0; aligned && j < 3; ++j) {
		const auto direction = sweep.axis[j];
		Point local{};
		for (int a = 0; a < 3; ++a) {
			local[a] = std::abs(direction.x * inverse.m[0][a] + direction.y * inverse.m[1][a] + direction.z * inverse.m[2][a]);
		}
		const double longest = (std::max)({local[0], local[1], local[2]});
		aligned = longest > 0 && std::count_if(local.begin(), local.end(), [&](double d) {return d > longest * epsilon;}) == 1;
	}
	Point half{};
	for (int a = 0; a < 3; ++a) {
		if (sweep.type == Collider::Type::Sphere) {
			half[a] = sweep.radius * std::hypot(inverse.m[0][a], inverse.m[1][a], inverse.m[2][a]);
		} else {
			for (int j = 0; j < 3; ++j) {
				auto axis = sweep.axis[j];
				half[a] +=
				    ToPoint(sweep.halfSize)[j] *
				    std::abs(axis.x * inverse.m[0][a] + axis.y * inverse.m[1][a] + axis.z * inverse.m[2][a]);
			}
		}
	}
	result = {TransformPoint(sweep.center, inverse), Vec(half), 1};
	for (double value : ToPoint(result.center)) {
		if (!std::isfinite(value)) {
			return false;
		}
	}
	for (double value : ToPoint(result.half)) {
		if (!std::isfinite(value)) {
			return false;
		}
	}
	return true;
}
void InspectSolid(const SceneDocument& doc, const SceneEntity& owner, const SceneEntity& e, Row& row,
                  const std::unordered_set<uint64_t>& refs, const std::unordered_set<std::string>& names) {
	const auto isCollider = [](const SceneComponent& c) {
		return c.type == "OBBCollider" || c.type == "SphereCollider";
	};
	const auto* c = Find(e, "OBBCollider");
	if (!c) {
		c = Find(e, "SphereCollider");
	}
	if (!c) {
		return;
	}
	if (std::count_if(e.components.begin(), e.components.end(), isCollider) > 1) {
		row.issue = Issue::ProtectedChild;
		return;
	}
	const bool child = e.id != owner.id;
	const bool insideOtherOwner = child && e.parentId != owner.id;
	const bool leaf = std::none_of(doc.GetEntities().begin(), doc.GetEntities().end(),
	                               [&](const SceneEntity& n) { return n.parentId == e.id; });
	Issue ignored{};
	const bool guarded = insideOtherOwner || GuardedBranch(doc, e, ignored) || refs.contains(e.id) ||
	                     names.contains(e.name) ||
	                     (child ? (!leaf || e.components.size() != 1) : !IsOrdinaryModel(e)) ||
	                     c->colliderIsTrigger || c->type != "OBBCollider" || c->colliderShape != "Box";
	if (c->meshApproxGenerated && !insideOtherOwner && (!child || guarded)) {
		row.issue = Issue::ProtectedChild;
	}
	Solid solid;
	solid.entity = e.id;
	solid.component = c->localId;
	solid.name = e.name;
	solid.generated = c->meshApproxGenerated && !insideOtherOwner;
	solid.protectedSolid = guarded;
	solid.active = e.active && c->enabled && c->colliderActive && !c->colliderIsTrigger;
	if (!ExistingBox(doc, owner, e, *c, solid.bounds, solid.aligned)) {
		row.issue = Issue::InvalidTransform;
	}
	const auto& t = e.transform;
	const auto& rotation = c->hitGeometryBoxRotation;
	solid.canonical = solid.generated && child && solid.active && t.translate.x == 0 && t.translate.y == 0 &&
		t.translate.z == 0 && t.scale.x == 1 && t.scale.y == 1 && t.scale.z == 1 &&
		t.rotate.x == 0 && t.rotate.y == 0 && t.rotate.z == 0 && t.rotate.w == 1 &&
		rotation.x == 0 && rotation.y == 0 && rotation.z == 0 && rotation.w == 1;
	if (solid.canonical && c->colliderSizeMultiplier.x >= .001f && c->colliderSizeMultiplier.y >= .001f &&
	    c->colliderSizeMultiplier.z >= .001f) {
		// 生成子のローカル値を直接使い、遠い配置のWorld往復誤差でIDを取り替えない。
		solid.bounds = {c->colliderOffset, c->colliderSizeMultiplier, 1};
	} else solid.canonical = false;
	solid.excluded = guarded || (!solid.active && !solid.generated);
	solid.layer = c->colliderLayer;
	solid.mask = c->colliderMask;
	row.solids.push_back(std::move(solid));
}
struct MeshSample {
	std::filesystem::path path;
	std::filesystem::file_time_type modified{};
	uintmax_t bytes = 0;
	Geometry geometry;
	Issue issue = Issue::ModelUnavailable;
};
MeshSample InspectMesh(const std::string& path) {
	MeshSample result;
	const auto file = EditableResourcePath::ResolveResource(StringUtility::ToPath(path)).lexically_normal();
	std::error_code ec;
	result.path = file;
	result.bytes = std::filesystem::file_size(file, ec);
	if (ec) {
		return result;
	}
	result.modified = std::filesystem::last_write_time(file, ec);
	if (ec) {
		return result;
	}
	const auto relative = file.lexically_relative(EditableResourcePath::ResolveResource("alley"));
	const bool alley = !relative.empty() && *relative.begin() != ".." && *relative.begin() != ".";
	Model::PreparedModelData parsed;
	std::vector<std::string> diagnostics;
	if (!Model::TryPrepareModelData(file, alley, parsed, diagnostics)) {
		return result;
	}
	result.issue = parsed.animations.empty() ? Generate(parsed.model, result.geometry) : Issue::UnsupportedGeometry;
	return result;
}
struct Filter {
	uint32_t layer = 0xffffffffu, mask = 0xffffffffu;
	bool operator==(const Filter&) const = default;
};
bool EqualVec(Vector3 a, Vector3 b) { return a.x == b.x && a.y == b.y && a.z == b.z; }
bool EqualBox(const Box& a, const Box& b) {
	return EqualVec(a.center, b.center) && EqualVec(a.half, b.half);
}
double Edge(const Box& box, int axis, int sign) {
	return ToPoint(box.center)[axis] + sign * ToPoint(box.half)[axis];
}
bool Coincident(const Box& a, const Box& b, int axis, int sign) {
	const auto x = Edge(a, axis, sign), y = Edge(b, axis, sign);
	const double roundoff = epsilon * (std::max)({1., std::abs(x), std::abs(y)});
	return std::abs(x - y) <= roundoff && Overlap(Projection(a, axis), Projection(b, axis), epsilon);
}
bool MatchesSurface(const Solid& s, const Box& b) {
	return s.aligned && Coincident(s.bounds, b, b.axis, b.outward);
}
Filter FilterOf(const Solid& s) { return {s.layer, s.mask}; }
Issue SelectFilter(Row& row, const Box& box, Filter& out) {
	std::optional<Filter> match;
	for (const auto& s : row.solids) {
		if (!s.active) continue;
		if (!MatchesSurface(s, box)) continue;
		const auto filter = FilterOf(s);
		if (match && !(*match == filter)) {
			row.problemSolid = s.entity;
			return Issue::AmbiguousFilter;
		}
		match = filter;
	}
	if (match) out = *match;
	// 新しい面に対応する旧面が無いとき、異なるフィルターから近さだけで選ばない。
	else {
		std::optional<Filter> single;
		for (const auto& s : row.solids) {
			if (!s.active) continue;
			if (single && !(*single == FilterOf(s))) {
				row.problemSolid = s.entity;
				return Issue::AmbiguousFilter;
			}
			single = FilterOf(s);
		}
		if (single) out = *single;
	}
	return Issue::None;
}
bool InteriorOverlap(const Box& a, const Box& b) {
	for (int axis = 0; axis < 3; ++axis) {
		if ((std::min)(Edge(a,axis,1), Edge(b,axis,1)) - (std::max)(Edge(a,axis,-1), Edge(b,axis,-1)) <= epsilon)
			return false;
	}
	return true;
}
Box FacePatch(const Box& old, int axis, int sign, Rect patch) {
	const int u = (axis + 1) % 3, v = (axis + 2) % 3;
	Point c{}, h{};
	c[axis] = Edge(old,axis,sign);
	c[u] = (patch.l + patch.r) * .5; c[v] = (patch.b + patch.t) * .5;
	h[u] = (patch.r - patch.l) * .5; h[v] = (patch.t - patch.b) * .5;
	return {Vec(c), Vec(h), axis, sign};
}

// 古い厚いSolidの外周と上面を検証する。隣接Solidの内部境界を除き、各面を
// 同じフィルターの新旧矩形の和で覆う。元の体積が中まで埋まる必要はない。
Issue Preserve(Row& row, const Solid& source, size_t& budget) {
	if (source.excluded || !source.active) return Issue::None;
	row.problemSolid = source.entity;
	if (!source.aligned) return Issue::LostSurface;
	for (int axis = 0; axis < 3; ++axis) {
		for (int sign : {-1, 1}) {
			if (axis == 1 && sign < 0) continue;
			const double edge = Edge(source.bounds,axis,sign);
			std::vector<Rect> needed{Projection(source.bounds,axis)};
			for (const auto& old : row.solids) {
				if (!budget) return Issue::WorkLimit;
				--budget;
				if (!old.active || !old.aligned || old.entity == source.entity || FilterOf(old) != FilterOf(source)) continue;
				const auto& box = old.bounds;
				const bool inside = sign * (Edge(box,axis,-sign) - edge) <= epsilon &&
				                    sign * (Edge(box,axis,sign) - edge) > epsilon;
				if (!inside && !(old.excluded && Coincident(source.bounds,box,axis,sign))) continue;
				if (!Subtract(needed, Projection(box,axis), epsilon, budget)) return Issue::WorkLimit;
			}
			for (const auto& planned : row.planned) {
				if (planned.layer != source.layer || planned.mask != source.mask ||
				    !Coincident(source.bounds,planned.bounds,axis,sign)) continue;
				if (!Subtract(needed, Projection(planned.bounds,axis), epsilon, budget)) return Issue::WorkLimit;
			}
			if (!needed.empty()) {
				row.problemFace = FacePatch(source.bounds,axis,sign,needed.front());
				return Issue::LostSurface;
			}
		}
	}
	row.problemSolid = 0;
	return Issue::None;
}

Issue BuildChanges(Row& row) {
	size_t budget = workLimit;
	std::unordered_set<uint64_t> matched;
	for (const auto& box : row.boxes) {
		row.problemFace = box;
		Filter filter;
		if (auto issue = SelectFilter(row,box,filter); issue != Issue::None) return issue;
		std::vector<Rect> uncovered{Projection(box,box.axis)};
		const Solid* partial = nullptr;
		for (const auto& s : row.solids) {
			if (!s.excluded || !s.active || !InteriorOverlap(box,s.bounds)) continue;
			if (MatchesSurface(s,box) && FilterOf(s) == filter) {
				if (!Subtract(uncovered,Projection(s.bounds,box.axis),epsilon,budget)) return Issue::WorkLimit;
				partial = &s;
			} else {
				// 除外した完全一致の隣接箱が壁と屋根の継ぎ目で接する場合、その既存の継ぎ目を維持する。
				const bool existingJoint = s.aligned && std::any_of(row.boxes.begin(),row.boxes.end(),[&](const Box& other) {
					return other.axis != box.axis && EqualBox(other,s.bounds);
				});
				if (!existingJoint) { row.problemSolid = s.entity; return Issue::Overlap; }
			}
		}
		if (uncovered.empty()) continue;
		if (partial) { row.problemSolid = partial->entity; return Issue::Overlap; }
		PlannedBox plan{box, filter.layer, filter.mask};
		for (const auto& s : row.solids) {
			if (s.generated && !s.excluded && s.canonical && !matched.contains(s.entity) &&
			    EqualBox(s.bounds,box) && FilterOf(s) == filter) {
				plan.reuse = s.entity;
				matched.insert(s.entity);
				break;
			}
		}
		row.planned.push_back(plan);
	}
	row.problemFace.reset();
	for (const auto& s : row.solids) {
		if (matched.contains(s.entity)) continue;
		if (auto issue = Preserve(row,s,budget); issue != Issue::None) return issue;
	}
	// 完全一致するIDを先に確保し、更新に使える残りだけを割り当てる。
	for (auto& s : row.solids) {
		if (s.excluded || matched.contains(s.entity)) continue;
		if (s.protectedSolid) return Issue::ProtectedChild;
		if (!s.generated) { s.change = Change::Disable; continue; }
		auto next = std::find_if(row.planned.begin(),row.planned.end(),[](const PlannedBox& b) {return !b.reuse;});
		if (next == row.planned.end()) s.change = Change::Remove;
		else { next->reuse = s.entity; s.change = Change::Update; }
	}
	return Issue::None;
}

Issue Replace(SceneDocument& doc, const Row& row) {
	for (const auto& plan : row.planned) {
		const auto& b = plan.bounds;
		uint64_t id = plan.reuse;
		if (id) {
			const auto old = std::find_if(row.solids.begin(),row.solids.end(),[&](const Solid& s) {return s.entity == id;});
			if (old == row.solids.end() || !old->generated || old->excluded || old->protectedSolid) return Issue::ProtectedChild;
			if (old->change == Change::Keep) continue;
		} else {
			id = doc.CreateEntity(b.axis == 1 ? "Support Collider" : "Wall Collider", row.id).id;
			if (!doc.AddComponent(id, "OBBCollider")) return Issue::ApplyFailed;
		}
		auto* child = doc.FindEntity(id);
		if (!child || child->parentId != row.id || child->components.size() != 1) return Issue::ProtectedChild;
		auto& c = child->components.front();
		if (c.type != "OBBCollider") return Issue::ProtectedChild;
		child->transform = {};
		child->active = true;
		c.enabled = true;
		c.colliderActive = true;
		c.meshApproxGenerated = true;
		c.colliderOffset = b.center;
		c.colliderSizeMultiplier = b.half;
		c.hitGeometryBoxRotation = {0, 0, 0, 1};
		c.colliderLayer = plan.layer;
		c.colliderMask = plan.mask;
		doc.MarkDirty();
	}
	for (const auto& s : row.solids) {
		if (s.excluded || s.change == Change::Keep || s.change == Change::Update) continue;
		if (s.protectedSolid) return Issue::ProtectedChild;
		if (s.change == Change::Remove) {
			if (!s.generated || !doc.RemoveEntity(s.entity)) return Issue::ApplyFailed;
			continue;
		}
		auto* entity = doc.FindEntity(s.entity);
		if (!entity || s.generated) return Issue::ProtectedChild;
		auto c = std::find_if(entity->components.begin(),entity->components.end(),[&](const auto& item) {
			return item.localId == s.component && item.type == "OBBCollider" && item.enabled;
		});
		if (c == entity->components.end()) return Issue::Stale;
		c->enabled = false;
		doc.MarkDirty();
	}
	return Issue::None;
}

struct References {
	std::unordered_set<uint64_t> refs;
	std::unordered_set<std::string> names;
	bool complete = true;
};

// 別Sceneからの明示Entity参照と背景参照も元のIDを必要とする。直起動時は制作元も調べる。
References ReadReferences(const SceneDocument& document, const SceneCatalog* catalog, const std::string& sceneId) {
	References found;
	document.CollectColliderAuthoringReferences(found.refs, found.names);
	if (sceneId.empty()) {
		return found; // 独立PrefabのローカルIDはScene間の参照先にならない。
	}
	if (!catalog) {
		found.complete = false;
		return found;
	}
	for (const auto& descriptor : catalog->GetScenes()) {
		if (descriptor.id == sceneId) {
			continue;
		}
		const auto path = StringUtility::ToPath(descriptor.filePath);
		const auto source = EditableResourcePath::ResolveForSave(path);
		const std::array paths{path, source};
		for (size_t i = 0; i < paths.size(); ++i) {
			if (i && (source.empty() || source == path)) {
				continue;
			}
			std::ifstream input(paths[i], std::ios::binary);
			try {
				const auto data = nlohmann::json::parse(input);
				for (const auto& entity : data.at("entities")) {
					auto components = entity.find("components");
					if (components == entity.end()) {
						continue;
					}
					if (!components->is_array()) {
						found.complete = false;
						continue;
					}
					for (const auto& c : *components) {
						if (c.value("type", std::string{}) != "EntityReference" || !c.contains("target")) {
							continue;
						}
						const auto& target = c.at("target");
						if (target.value("sceneId", std::string{}) == sceneId) {
							found.refs.insert(target.at("entityId").get<uint64_t>());
						}
					}
				}
				if (const auto ref = data.find("visualReference");
				    ref != data.end() && ref->value("sourceSceneId", std::string{}) == sceneId) {
					found.refs.insert(ref->at("surfaceEntityId").get<uint64_t>());
					for (const auto& id : ref->at("rootEntityIds")) {
						found.refs.insert(id.get<uint64_t>());
					}
				}
			} catch (const nlohmann::json::exception&) {
				found.complete = false;
			}
		}
	}
	return found;
}
void CollectSolids(const SceneDocument& document, const SceneEntity& owner, Row& row, const References& found) {
	InspectSolid(document, owner, owner, row, found.refs, found.names);
	for (const auto& e : document.GetEntities()) {
		if (e.id != owner.id && (Find(e, "OBBCollider") || Find(e, "SphereCollider")) &&
		    document.IsDescendantOf(e.id, owner.id)) {
			InspectSolid(document, owner, e, row, found.refs, found.names);
		}
	}
	if (!found.complete && !row.solids.empty()) {
		row.issue = Issue::UnknownReferences;
	}
}
} // namespace

Plan Inspect(const SceneDocument& document, uint64_t root, bool folder, const SceneCatalog* catalog,
             const std::string& sceneId) {
	Plan plan;
	plan.root = root;
	plan.folder = folder;
	plan.generation = document.GetContentGeneration();
	plan.revision = document.GetRevision();
	const auto found = ReadReferences(document, catalog, sceneId);
	std::map<std::string, MeshSample> meshes;
	for (const auto& e : document.GetEntities()) {
		if (folder ? e.parentId != root : e.id != root) {
			continue;
		}
		auto& row = plan.rows.emplace_back();
		row.id = e.id;
		row.name = e.name;
		const auto* mesh = Find(e, "MeshRenderer");
		if (!mesh || mesh->modelPath.empty() || e.folder) {
			row.issue = Issue::NoModel;
			continue;
		}
		row.model = mesh->modelPath;
		const auto world = SceneTransformResolver::ResolveSceneWorldMatrix(document, e);
		if (!StaticBasis(world)) {
			row.issue = Issue::InvalidTransform;
			continue;
		}
		CollectSolids(document, e, row, found);
		if (document.IsPrefabVariant()) {
			row.issue = Issue::Prefab;
			continue;
		}
		Issue protectedReason{};
		if (GuardedBranch(document, e, protectedReason)) {
			row.issue = protectedReason;
			continue;
		}
		if (!mesh->enabled || !IsOrdinaryModel(e)) {
			row.issue = Issue::Special;
			continue;
		}
		const auto length = [&](int axis) {
			return std::hypot(world.m[axis][0], world.m[axis][1], world.m[axis][2]);
		};
		row.worldScale = {float(length(0)), float(length(1)), float(length(2))};
		auto [it, inserted] = meshes.try_emplace(row.model);
		if (inserted) {
			it->second = InspectMesh(row.model);
		}
		const auto& sample = it->second;
		row.file = sample.path;
		row.modified = sample.modified;
		row.bytes = sample.bytes;
		row.boxes = sample.geometry.boxes;
		row.openings = sample.geometry.openings;
		row.missing = sample.geometry.missing;
		row.surfaceIssues = sample.geometry.issues;
		if (row.issue == Issue::None) row.issue = sample.issue;
	}
	for (auto& row : plan.rows) {
		row.geometryIssue = row.issue;
		Resolve(row);
		row.selected = row.issue == Issue::None;
	}
	std::stable_partition(plan.rows.begin(), plan.rows.end(), [](const Row& row) { return row.issue != Issue::NoModel; });
	return plan;
}
void Resolve(Row& row) {
	row.problemFace.reset();
	row.problemSolid = 0;
	row.planned.clear();
	for (auto& s : row.solids) s.change = Change::Keep;
	row.issue = row.geometryIssue;
	if (row.issue != Issue::None) return;
	row.issue = BuildChanges(row);
	if (row.issue != Issue::None) {
		row.planned.clear();
		for (auto& s : row.solids) s.change = Change::Keep;
	}
}

Issue Apply(SceneDocument& document, const Plan& plan, uint64_t& failedRow, const SceneCatalog* catalog,
            const std::string& sceneId) {
	if (document.GetContentGeneration() != plan.generation || document.GetRevision() != plan.revision) {
		return Issue::Stale;
	}
	const auto found = ReadReferences(document, catalog, sceneId);
	std::vector<Row> verified;
	std::map<std::string, MeshSample> meshes;
	for (const auto& row : plan.rows) {
		if (row.selected) {
			failedRow = row.id;
			if (row.issue != Issue::None) {
				return row.issue;
			}
			const auto* owner = document.FindEntity(row.id);
			const auto* renderer = owner ? Find(*owner, "MeshRenderer") : nullptr;
			Issue protectedReason{};
			if (!renderer || !renderer->enabled || renderer->modelPath != row.model || !IsOrdinaryModel(*owner) ||
			    !StaticBasis(SceneTransformResolver::ResolveSceneWorldMatrix(document, *owner)) ||
			    document.IsPrefabVariant() || (plan.folder && owner->parentId != plan.root) ||
			    GuardedBranch(document, *owner, protectedReason)) {
				return Issue::Stale;
			}
			Row latest;
			latest.id = row.id;
			CollectSolids(document, *owner, latest, found);
			if (latest.issue != Issue::None) {
				return latest.issue;
			}
			if (latest.solids.size() != row.solids.size()) {
				return Issue::Stale;
			}
			for (size_t i = 0; i < latest.solids.size(); ++i) {
				const auto& a = row.solids[i];
				const auto& b = latest.solids[i];
				if (a.entity != b.entity || a.component != b.component || a.name != b.name ||
				    a.generated != b.generated || a.active != b.active || a.protectedSolid != b.protectedSolid ||
				    a.aligned != b.aligned || a.canonical != b.canonical || a.layer != b.layer || a.mask != b.mask ||
				    !EqualBox(a.bounds, b.bounds)) {
					return Issue::Stale;
				}
			}
			auto [it, inserted] = meshes.try_emplace(row.model);
			if (inserted) it->second = InspectMesh(row.model);
			const auto& sample = it->second;
			if (sample.issue != Issue::None || sample.path != row.file || sample.bytes != row.bytes ||
			    sample.modified != row.modified || sample.geometry.boxes.size() != row.boxes.size()) return Issue::Stale;
			latest.boxes = sample.geometry.boxes;
			for (size_t i = 0; i < row.boxes.size(); ++i) {
				const auto& a = row.boxes[i];
				const auto& b = latest.boxes[i];
				if (!EqualBox(a,b) || a.axis != b.axis || a.outward != b.outward) return Issue::Stale;
			}
			for (size_t i = 0; i < row.solids.size(); ++i) latest.solids[i].excluded = row.solids[i].excluded;
			Resolve(latest);
			if (latest.issue != Issue::None) return latest.issue;
			if (latest.planned.size() != row.planned.size()) return Issue::Stale;
			for (size_t i = 0; i < row.planned.size(); ++i) {
				const auto& a = row.planned[i];
				const auto& b = latest.planned[i];
				if (!EqualBox(a.bounds,b.bounds) || a.layer != b.layer || a.mask != b.mask || a.reuse != b.reuse)
					return Issue::Stale;
			}
			for (size_t i = 0; i < row.solids.size(); ++i)
				if (row.solids[i].change != latest.solids[i].change) return Issue::Stale;
			verified.push_back(std::move(latest));
		}
	}
	// 選択全件の照合が終わるまで候補文書にも触れない。途中失敗時は一切採用しない。
	SceneDocument candidate = document;
	for (const auto& row : verified) {
		failedRow = row.id;
		if (const auto error = Replace(candidate,row); error != Issue::None) return error;
	}
	if (candidate.GetRevision() != plan.revision) {
		document = std::move(candidate);
	}
	return Issue::None;
}

const char* Explain(Issue issue, bool ja) {
	switch (issue) {
	case Issue::None:
		return ja ? "生成可能" : "Ready";
	case Issue::NoModel:
		return ja ? "フォルダーまたはモデル未設定" : "Folder or missing model";
	case Issue::Locked:
		return ja ? "所有階層のロックを確認してください。" : "Check the owner hierarchy for locks.";
	case Issue::Prefab:
		return ja ? "リンク配置・Variantは原本Prefabを開いてください。"
		          : "Open the source prefab for linked instances or variants.";
	case Issue::Special:
		return ja ? "静的なモデルと通常のSolidを選んでください。"
		          : "Select a static mesh with ordinary solid colliders.";
	case Issue::InvalidTransform:
		return ja ? "正のスケール・直交する軸が必要です。" : "Use positive scales and orthogonal axes.";
	case Issue::ModelUnavailable:
		return ja ? "モデルの参照とファイルを確認してください。" : "Check the mesh reference and file.";
	case Issue::ObliqueSurface:
		return ja ? "斜めの面が外壁や通路の縁に残ります。赤い範囲を手作り判定で維持するか、部位を分けてください。"
		          : "An inclined face may form a wall or passage edge. Keep manual collision at the red area or split the model.";
	case Issue::UncoveredSurface:
		return ja ? "開口の縁を矩形で覆えません。赤い範囲を分けて手動で調整してください。"
		          : "A rectangle cannot preserve this opening edge. Separate the red area and adjust it manually.";
	case Issue::ThinSurface:
		return ja ? "薄い箱が別の高さや奥行きに届きます。赤い面を分けてください。"
		          : "The box would cross another height or depth. Split the marked surface.";
	case Issue::WorkLimit:
		return ja ? "面の分割が作業上限を超えます。屋根や壁を別のモデルに分けてください。"
		          : "Surface subdivision exceeded the work limit. Split the roof or walls into separate models.";
	case Issue::LostSurface:
		return ja ? "元の支持範囲や壁の端を保てません。該当判定を変更から除外するか、面を手動で調整してください。"
		          : "An existing support or wall boundary would be lost. Exclude the collider or adjust that surface manually.";
	case Issue::TooManyBoxes:
		return ja ? "12箱を超えます。モデルを面ごとに分けてください。"
		          : "More than 12 boxes are needed. Split the model into surfaces.";
	case Issue::UnsupportedGeometry:
		return ja ? "静的な水平面・軸沿いの壁に分けてください。"
		          : "Split into static horizontal surfaces and axis-aligned walls.";
	case Issue::ProtectedChild:
		return ja ? "子・参照・追加部品のある生成判定を個別に確認してください。"
		          : "Inspect generated colliders with references, children or extra components.";
	case Issue::UnknownReferences:
		return ja ? "別Sceneからの参照を確認できません。登録Sceneのファイルを確認して開き直してください。"
		          : "References could not be checked. Verify the registered scene files and reopen this list.";
	case Issue::Overlap:
		return ja ? "残す判定と生成面が一部重なります。除外設定を見直すか、重なる面を手動で分けてください。"
		          : "A retained collider partially overlaps a new surface. Review exclusions or split the overlap manually.";
	case Issue::AmbiguousFilter:
		return ja ? "面の衝突設定を一意に引き継げません。該当判定の用途を確認し、部位を分けてください。"
		          : "Source filters conflict. Separate these solids.";
	case Issue::Stale:
		return ja ? "文書またはモデルが変わりました。一覧を開き直してください。"
		          : "The document or model changed. Reopen the list.";
	default:
		return ja ? "生成できません。所有階層とColliderを確認してください。"
		          : "Generation failed. Check collider ownership and hierarchy.";
	}
}
} // namespace MeshColliderAuthoring

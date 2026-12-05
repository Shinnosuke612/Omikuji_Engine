// 役割: 読込済み静的モデルを平面分割し、元の材質を参照する派生素材として保存する。
#include "ModelFracture.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <exception>
#include <fstream>
#include <limits>
#include <map>
#include <numeric>
#include <stdexcept>
#include <string_view>
#include "../externals/nlohmann/json.hpp"
#include "../utility/EditableResourcePath.h"
#include "../utility/StringUtility.h"

namespace ModelFracture {
namespace {
using Json = nlohmann::json;
using Vertex = Model::VertexData;
using Key = std::array<float, 3>;
constexpr uint32_t kGeometryOnlyVersion = 1;
constexpr uint32_t kMotionVersion = 2;
constexpr uint32_t kGeneratorVersion = 1;
constexpr size_t kMaxSourceFaces = 60000;
constexpr size_t kMaxOutputFaces = 240000;
constexpr size_t kMaxCutEdges = 2048;
constexpr uintmax_t kMaxFileBytes = 192ull * 1024 * 1024;
constexpr float kMaxCoordinate = 1000000.0f;

struct Triangle {
	std::array<Vertex, 3> vertices;
	uint32_t material;
};
struct Surface {
	bool closed = true;
	std::vector<Triangle> triangles;
};
using Chunk = std::vector<Surface>;

Key Position(const Vertex& v) { return {v.position.x, v.position.y, v.position.z}; }
Vector3 Vec(const Key& p) { return {p[0], p[1], p[2]}; }
Vector3 Sub(Vector3 a, Vector3 b) { return {a.x-b.x, a.y-b.y, a.z-b.z}; }
double Dot(Vector3 a, Vector3 b) {
	return double(a.x)*b.x + double(a.y)*b.y + double(a.z)*b.z;
}
Vector3 Cross(Vector3 a, Vector3 b) {
	return {a.y*b.z-a.z*b.y, a.z*b.x-a.x*b.z, a.x*b.y-a.y*b.x};
}
Vector3 Unit(Vector3 v) {
	const auto length = std::sqrt(Dot(v,v));
	return length > 0 ? Vector3{float(v.x/length),float(v.y/length),float(v.z/length)} : v;
}
bool Scalar(float v) { return std::isfinite(v) && std::abs(v) <= kMaxCoordinate; }
bool VertexValid(const Vertex& v) {
	return Scalar(v.position.x) && Scalar(v.position.y) && Scalar(v.position.z) && v.position.w == 1 &&
		Scalar(v.normal.x) && Scalar(v.normal.y) && Scalar(v.normal.z) &&
		Scalar(v.texcoord.x) && Scalar(v.texcoord.y);
}
bool HasArea(const Vertex& a, const Vertex& b, const Vertex& c) {
	const auto p = Vec(Position(a));
	const auto area = Cross(Sub(Vec(Position(b)),p), Sub(Vec(Position(c)),p));
	return Dot(area,area) > 0;
}

bool Fail(std::string& diagnostic, const char* message) {
	diagnostic = message;
	return false;
}

std::string NormalizeSource(const std::string& value) {
	if (value.empty() || value.size() > 4096 || value.find('\0') != std::string::npos ||
		value.find(':') != std::string::npos) return {};
	auto path = StringUtility::ToPath(value);
	if (path.has_root_path()) return {};
	if (*path.begin() != L"resources") path = std::filesystem::path(L"resources") / path;
	path = path.lexically_normal();
	if (path.empty() || *path.begin() != L"resources" || !path.has_filename() ||
		path == L"resources") return {};
	auto extension = path.extension().wstring();
	for (auto& ch : extension) {
		if (ch >= L'A' && ch <= L'Z') ch += L'a' - L'A';
	}
	if (extension != L".obj" && extension != L".glb" && extension != L".gltf") return {};
	const auto utf8 = path.generic_u8string();
	return {utf8.begin(),utf8.end()};
}

bool Inside(const std::filesystem::path& path, const std::filesystem::path& directory) {
	const auto relative = path.lexically_relative(directory);
	return !relative.empty() && relative != L"." && !relative.has_root_path() && *relative.begin() != L"..";
}

bool SourceExists(const std::string& logical) {
	const auto root = std::filesystem::canonical(EditableResourcePath::ResolveResource(L"resources"));
	const auto resolved = std::filesystem::canonical(EditableResourcePath::ResolveResource(StringUtility::ToPath(logical)));
	return Inside(resolved, root) && std::filesystem::is_regular_file(resolved);
}

bool RecipeValid(const Recipe& recipe, size_t meshes) {
	const auto& c = recipe.cutColor;
	if (!recipe.pieceCount || recipe.pieceCount > kMaxPieces || recipe.subMeshes.size() > meshes ||
		!Scalar(c.x) || !Scalar(c.y) || !Scalar(c.z) || c.x < 0 || c.y < 0 || c.z < 0 ||
		!std::isfinite(c.w) || c.w < 0 || c.w > 1) return false;
	auto ordered = recipe.subMeshes;
	std::sort(ordered.begin(), ordered.end());
	return ordered.empty() || (ordered.back() < meshes &&
		std::adjacent_find(ordered.begin(), ordered.end()) == ordered.end());
}

// 固定のバイト順でハッシュする。画像・色の変更では、元スロットへの割当を維持する。
class Identity {
public:
	void Word(uint32_t bits) {
		for (unsigned shift = 0; shift != 32; shift += 8) Byte(static_cast<uint8_t>(bits >> shift));
	}
	void Number(float v) { Word(v == 0 ? 0 : std::bit_cast<uint32_t>(v)); }
	void Text(std::string_view v) {
		Word(static_cast<uint32_t>(v.size()));
		for (unsigned char c : v) Byte(c);
	}
	std::string Hex() const {
		std::string out(16, '0');
		for (size_t i = 0; i < out.size(); ++i) out[15-i] = "0123456789abcdef"[(hash_ >> (4*i)) & 15];
		return out;
	}
private:
	void Byte(uint8_t value) { hash_ = (hash_ ^ value) * 1099511628211ull; }
	uint64_t hash_ = 14695981039346656037ull;
};

bool ReadSource(const Model::ModelData& source, const Recipe& recipe, std::string& identity,
	std::vector<Triangle>* out, std::string& diagnostic) {
	if (source.hasSkinning || !source.skinClusterData.empty()) {
		return Fail(diagnostic, "Skinned models are unsupported. Choose a rigid model.");
	}
	if (source.vendingGlassMaterialIndex) {
		return Fail(diagnostic, "The model uses a special glass pass. Choose a model with standard materials.");
	}
	if (source.indices.empty() || source.indices.size() > 3*kMaxSourceFaces ||
		source.vertices.size() > 3*kMaxSourceFaces || source.subMeshes.empty() ||
		source.materials.empty() || source.materials.size() > 4096 ||
		!RecipeValid(recipe, source.subMeshes.size())) return Fail(diagnostic, "Invalid recipe or input mesh budget.");
	std::vector<bool> selected(source.subMeshes.size(), recipe.subMeshes.empty());
	for (auto index : recipe.subMeshes) selected[index] = true;
	Identity hash;
	hash.Word(static_cast<uint32_t>(source.materials.size()));
	for (const auto& material : source.materials) hash.Text(material.name);
	uint32_t end = 0;
	bool hasSelectedFaces = false;
	for (size_t i = 0; i < source.subMeshes.size(); ++i) {
		const auto& range = source.subMeshes[i];
		if (range.firstIndex != end || range.indexCount % 3 ||
			range.indexCount > source.indices.size() - end || range.materialIndex >= source.materials.size()) {
			return Fail(diagnostic, "Invalid original submesh index or material range.");
		}
		end += range.indexCount;
		hash.Text(range.name);
		hash.Word(range.materialIndex);
		hash.Word(range.indexCount);
		for (uint32_t first = range.firstIndex; first < end; first += 3) {
			Triangle triangle{{}, range.materialIndex};
			for (uint32_t j = 0; j < 3; ++j) {
				const auto index = source.indices[first+j];
				if (index >= source.vertices.size() || !VertexValid(source.vertices[index])) {
					return Fail(diagnostic, "Invalid original vertex, UV, normal, or index.");
				}
				const auto& v = source.vertices[index];
				triangle.vertices[j] = v;
				for (float f : {v.position.x,v.position.y,v.position.z,v.normal.x,v.normal.y,v.normal.z,
					v.texcoord.x,v.texcoord.y}) hash.Number(f);
			}
			if (!selected[i]) continue;
			hasSelectedFaces = true;
			if (!HasArea(triangle.vertices[0], triangle.vertices[1], triangle.vertices[2])) {
				diagnostic = "Degenerate face in submesh " + std::to_string(i) +
					" (" + range.name + "). Repair the source mesh.";
				return false;
			}
			if (out) out->push_back(triangle);
		}
	}
	if (source.indices.size() != end || !hasSelectedFaces) {
		return Fail(diagnostic, "No selected triangles or incomplete source index ranges.");
	}
	identity = hash.Hex();
	return true;
}

bool MakeSurfaces(const std::vector<Triangle>& triangles, Chunk& surfaces, std::string& diagnostic) {
	struct Edge { size_t face; bool forward; bool paired = false; };
	std::map<std::pair<Key, Key>, Edge> edges;
	std::vector<size_t> parents(triangles.size());
	std::iota(parents.begin(), parents.end(), 0);
	const auto root = [&](size_t x) {
		while (parents[x] != x) {
			parents[x] = parents[parents[x]];
			x = parents[x];
		}
		return x;
	};
	// 頂点属性を共有しないUV継ぎ目も、位置が同じ辺なら隣接判定だけを共有する。
	for (size_t f = 0; f < triangles.size(); ++f) {
		const auto& vertices = triangles[f].vertices;
		for (size_t i = 0; i < 3; ++i) {
			const auto a = Position(vertices[i]);
			const auto b = Position(vertices[(i+1)%3]);
			const auto [it, inserted] = edges.try_emplace(std::minmax(a,b), Edge{f,a < b});
			if (inserted) continue;
			auto& edge = it->second;
			if (edge.paired || edge.forward == (a < b)) {
				diagnostic = "Non-manifold edge or inconsistent winding at source face " +
					std::to_string(f) + ". Split coincident shells or repair the face winding.";
				return false;
			}
			edge.paired = true;
			const auto previous = root(edge.face);
			const auto current = root(f);
			if (previous != current) parents[previous] = current;
		}
	}
	std::map<size_t, size_t> componentIndices;
	for (size_t f = 0; f < triangles.size(); ++f) {
		const auto [it, inserted] = componentIndices.try_emplace(root(f), surfaces.size());
		if (inserted) surfaces.emplace_back();
		surfaces[it->second].triangles.push_back(triangles[f]);
	}
	for (const auto& [key, edge] : edges) {
		if (!edge.paired) surfaces[componentIndices.at(root(edge.face))].closed = false;
	}
	return true;
}

struct Plane {
	Vector3 normal;
	double offset;
	double Distance(const Vertex& v) const { return Dot(normal,Vec(Position(v))) - offset; }
};

Vertex Intersection(const Vertex& a, const Vertex& b, double da, double db) {
	// 辺の両側で同じ順序にそろえ、UVが違っても交点位置をビット単位で一致させる。
	if (Position(b) < Position(a)) return Intersection(b,a,db,da);
	const float t = static_cast<float>(da/(da-db));
	const auto lerp = [t](float x, float y) { return std::lerp(x,y,t); };
	return {
		{lerp(a.position.x,b.position.x),lerp(a.position.y,b.position.y),lerp(a.position.z,b.position.z),1},
		{lerp(a.texcoord.x,b.texcoord.x),lerp(a.texcoord.y,b.texcoord.y)},
		Unit({lerp(a.normal.x,b.normal.x),lerp(a.normal.y,b.normal.y),lerp(a.normal.z,b.normal.z)})
	};
}

using Segment = std::pair<Key, Key>;
using Loop = std::vector<Key>;

bool MakeLoops(const std::vector<Segment>& segments, std::vector<Loop>& loops) {
	if (segments.size() > kMaxCutEdges) return false;
	std::map<Key, std::vector<Key>> neighbors;
	for (const auto& [a,b] : segments) {
		if (a == b) return false;
		neighbors[a].push_back(b);
		neighbors[b].push_back(a);
	}
	for (const auto& [p, adjacent] : neighbors) {
		if (adjacent.size() != 2 || adjacent[0] == adjacent[1]) return false;
	}
	while (!neighbors.empty()) {
		const auto start = neighbors.begin()->first;
		auto p = neighbors.begin()->second.front();
		auto previous = start;
		Loop loop{start};
		neighbors.erase(start);
		while (p != start) {
			const auto it = neighbors.find(p);
			if (it == neighbors.end()) return false;
			const auto& adjacent = it->second;
			if (adjacent[0] != previous && adjacent[1] != previous) return false;
			const auto next = adjacent[adjacent[0] == previous ? 1 : 0];
			loop.push_back(p);
			neighbors.erase(it);
			previous = p;
			p = next;
		}
		if (loop.size() < 3) return false;
		loops.push_back(std::move(loop));
	}
	return true;
}

struct Point2 { double x, y; };
using Ring = std::vector<uint32_t>;

double Turn(Point2 a, Point2 b, Point2 c) {
	return (b.x-a.x)*(c.y-a.y) - (b.y-a.y)*(c.x-a.x);
}
double Area(const Ring& ring, const std::vector<Point2>& points) {
	double sum = 0;
	for (size_t i = 0; i < ring.size(); ++i) {
		const auto a = points[ring[i]];
		const auto b = points[ring[(i+1)%ring.size()]];
		sum += a.x*b.y - a.y*b.x;
	}
	return sum/2;
}
bool Contains(Point2 point, const Ring& ring, const std::vector<Point2>& points) {
	bool inside = false;
	for (size_t i = 0; i < ring.size(); ++i) {
		const auto a = points[ring[i]];
		const auto b = points[ring[(i+1)%ring.size()]];
		if ((a.y > point.y) != (b.y > point.y) &&
			point.x < a.x + (b.x-a.x)*(point.y-a.y)/(b.y-a.y)) inside = !inside;
	}
	return inside;
}

bool Crosses(Point2 a, Point2 b, Point2 c, Point2 d) {
	const double x = Turn(a,b,c), y = Turn(a,b,d), z = Turn(c,d,a), w = Turn(c,d,b);
	const auto between = [](double a0, double a1, double p) {
		return p >= (std::min)(a0,a1) && p <= (std::max)(a0,a1);
	};
	const auto on = [&](Point2 p, Point2 q, Point2 r) {
		return between(p.x,q.x,r.x) && between(p.y,q.y,r.y);
	};
	if (x == 0 && on(a,b,c)) return true;
	if (y == 0 && on(a,b,d)) return true;
	if (z == 0 && on(c,d,a)) return true;
	if (w == 0 && on(c,d,b)) return true;
	return (x > 0) != (y > 0) && (z > 0) != (w > 0);
}

// 穴の輪郭を逆向きにつなぎ、橋の往復を含む一つの輪郭として三角形化する。
bool JoinHole(Ring& outline, const Ring& hole, const std::vector<Ring>& rings,
	const std::vector<Point2>& points, size_t parent) {
	const auto right = std::max_element(hole.begin(),hole.end(),[&](uint32_t a,uint32_t b) {
		return points[a].x < points[b].x;
	});
	const auto holeIndex = static_cast<size_t>(right-hole.begin());
	const auto start = points[*right];
	double bestDistance = std::numeric_limits<double>::infinity();
	size_t best = outline.size();
	const auto hits = [&](uint32_t end, const Ring& ring) {
		for (size_t i = 0; i < ring.size(); ++i) {
			const uint32_t a = ring[i], b = ring[(i+1)%ring.size()];
			if (a == *right || b == *right || a == end || b == end) continue;
			if (Crosses(start,points[end],points[a],points[b])) return true;
		}
		return false;
	};
	for (size_t i = 0; i < outline.size(); ++i) {
		const auto end = points[outline[i]];
		const auto dx = start.x-end.x, dy = start.y-end.y;
		const auto distance = dx*dx+dy*dy;
		if (distance <= 0 || distance >= bestDistance || hits(outline[i],outline) ||
			std::any_of(rings.begin(),rings.end(),[&](const Ring& ring) { return hits(outline[i],ring); })) continue;
		const Point2 midpoint{(start.x+end.x)/2,(start.y+end.y)/2};
		if (!Contains(midpoint,rings[parent],points)) continue;
		unsigned coverage = 0;
		for (const auto& ring : rings) coverage += Contains(midpoint,ring,points) ? 1u : 0u;
		if (coverage % 2 == 0) continue;
		bestDistance = distance;
		best = i;
	}
	if (best == outline.size()) return false;
	Ring joined(outline.begin(),outline.begin()+best+1);
	for (size_t n = 0; n <= hole.size(); ++n) joined.push_back(hole[(holeIndex+n)%hole.size()]);
	joined.insert(joined.end(),outline.begin()+best,outline.end());
	outline = std::move(joined);
	return true;
}

bool Triangulate(Ring contour, const std::vector<Point2>& points,
	std::vector<std::array<uint32_t,3>>& triangles) {
	double span = 0;
	const auto origin = points[contour.front()];
	for (auto index : contour) {
		const auto p = points[index];
		span = (std::max)(span,(std::max)(std::abs(p.x-origin.x),std::abs(p.y-origin.y)));
	}
	const auto positive = [&](uint32_t a, uint32_t b, uint32_t c) {
		const auto p = points[a], q = points[b], r = points[c];
		const double edge = (std::max)({std::hypot(p.x-q.x,p.y-q.y),std::hypot(q.x-r.x,q.y-r.y),
			std::hypot(r.x-p.x,r.y-p.y)});
		return Turn(p,q,r) > 1e-6*span*edge;
	};
	while (contour.size() >= 3) {
		bool clipped = false;
		for (size_t i = 0; i < contour.size(); ++i) {
			const auto a = contour[(i+contour.size()-1)%contour.size()];
			const auto b = contour[i];
			const auto c = contour[(i+1)%contour.size()];
			if (!positive(a,b,c)) continue;
			// ほぼ一直線の最後の三点を残す耳は、floatの支点相対化で面順が反転し得る。
			if (contour.size() == 4 && !positive(a,c,contour[(i+2)%4])) continue;
			const auto containsOther = [&](uint32_t p) {
				return p != a && p != b && p != c &&
					Turn(points[a],points[b],points[p]) >= 0 &&
					Turn(points[b],points[c],points[p]) >= 0 &&
					Turn(points[c],points[a],points[p]) >= 0;
			};
			// 輪郭上の中間点を残し、外面との接続にT字の辺を作らない。
			if (std::any_of(contour.begin(),contour.end(),containsOther)) continue;
			triangles.push_back({a,b,c});
			contour.erase(contour.begin()+i);
			clipped = true;
			break;
		}
		if (!clipped) return false;
	}
	return true;
}

bool AddCaps(const Plane& plane, const std::vector<Segment>& segments, Surface& low, Surface& high) {
	std::vector<Loop> loops;
	if (!MakeLoops(segments,loops) || loops.empty()) return false;
	const Vector3 tangent = Unit(Cross(std::abs(plane.normal.y) < 0.8f ? Vector3{0,1,0} : Vector3{1,0,0},plane.normal));
	const Vector3 bitangent = Cross(plane.normal,tangent);
	const auto origin = Vec(loops.front().front());
	std::vector<Key> positions;
	std::vector<Point2> points;
	std::vector<Ring> rings;
	for (const auto& loop : loops) {
		auto& ring = rings.emplace_back();
		for (const auto& p : loop) {
			const auto q = Sub(Vec(p),origin);
			ring.push_back(static_cast<uint32_t>(positions.size()));
			positions.push_back(p);
			points.push_back({Dot(q,tangent),Dot(q,bitangent)});
		}
	}
	std::vector<double> areas;
	for (size_t r = 0; r < rings.size(); ++r) {
		const auto& ring = rings[r];
		areas.push_back(Area(ring,points));
		if (areas.back() == 0) return false;
		for (size_t i = 0; i < ring.size(); ++i) {
			const auto a = ring[i], b = ring[(i+1)%ring.size()];
			for (size_t s = r; s < rings.size(); ++s) {
				const auto& other = rings[s];
				for (size_t j = s == r ? i+1 : 0; j < other.size(); ++j) {
					const auto c = other[j], d = other[(j+1)%other.size()];
					if (a == d || b == c) continue;
					if (Crosses(points[a],points[b],points[c],points[d])) return false;
				}
			}
		}
	}
	std::vector<size_t> parents(rings.size(),rings.size());
	std::vector<size_t> depth(rings.size());
	for (size_t i = 0; i < rings.size(); ++i) {
		for (size_t j = 0; j < rings.size(); ++j) {
			if (i == j || !Contains(points[rings[i][0]],rings[j],points)) continue;
			++depth[i];
			if (parents[i] == rings.size() || std::abs(areas[j]) < std::abs(areas[parents[i]])) parents[i] = j;
		}
		if ((areas[i] > 0) != (depth[i] % 2 == 0)) std::reverse(rings[i].begin(),rings[i].end());
	}
	std::vector<std::array<uint32_t,3>> caps;
	for (size_t i = 0; i < rings.size(); ++i) {
		if (depth[i] % 2) continue;
		auto outline = rings[i];
		for (size_t j = 0; j < rings.size(); ++j) {
			if (parents[j] == i && !JoinHole(outline,rings[j],rings,points,i)) return false;
		}
		if (!Triangulate(std::move(outline),points,caps)) return false;
	}
	for (const auto& indices : caps) {
		Triangle triangle{{},kCutMaterial};
		for (size_t i = 0; i < 3; ++i) {
			const auto p = Vec(positions[indices[i]]);
			const auto uv = points[indices[i]];
			triangle.vertices[i] = {{p.x,p.y,p.z,1},{float(uv.x),float(uv.y)},plane.normal};
		}
		if (!HasArea(triangle.vertices[0],triangle.vertices[1],triangle.vertices[2])) return false;
		low.triangles.push_back(triangle);
		std::swap(triangle.vertices[1],triangle.vertices[2]);
		for (auto& v : triangle.vertices) v.normal = {-plane.normal.x,-plane.normal.y,-plane.normal.z};
		high.triangles.push_back(triangle);
	}
	return true;
}

bool Split(const Chunk& input, const Plane& plane, double epsilon, Chunk& low, Chunk& high) {
	for (const auto& surface : input) {
		Surface below{surface.closed}, above{surface.closed};
		std::vector<Segment> segments;
		for (const auto& triangle : surface.triangles) {
			std::array<double,3> distances{};
			std::array<Vertex,4> a{}, b{};
			std::array<Key,2> crossings{};
			size_t aCount = 0, bCount = 0, crossingCount = 0;
			for (size_t i = 0; i < 3; ++i) {
				distances[i] = plane.Distance(triangle.vertices[i]);
				if (std::abs(distances[i]) <= epsilon) return false;
			}
			for (size_t i = 0; i < 3; ++i) {
				const auto j = (i+1)%3;
				const bool isLow = distances[i] < 0;
				const auto& v = triangle.vertices[i];
				if (isLow) a[aCount++] = v;
				else b[bCount++] = v;
				if (isLow != (distances[j] < 0)) {
					const auto cross = Intersection(v,triangle.vertices[j],distances[i],distances[j]);
					a[aCount++] = cross;
					b[bCount++] = cross;
					crossings[crossingCount++] = Position(cross);
				}
			}
			const auto emit = [&](Surface& output, const std::array<Vertex,4>& polygon, size_t count) {
				for (size_t i = 2; i < count; ++i) {
					if (!HasArea(polygon[0],polygon[i-1],polygon[i])) return false;
					output.triangles.push_back({{polygon[0],polygon[i-1],polygon[i]},triangle.material});
				}
				return true;
			};
			if (!emit(below,a,aCount) || !emit(above,b,bCount)) return false;
			if (surface.closed && crossingCount == 2) segments.push_back({crossings[0],crossings[1]});
		}
		if (!segments.empty() && !AddCaps(plane,segments,below,above)) return false;
		if (!below.triangles.empty()) low.push_back(std::move(below));
		if (!above.triangles.empty()) high.push_back(std::move(above));
	}
	return !low.empty() && !high.empty();
}

struct Bounds {
	Key min{INFINITY,INFINITY,INFINITY};
	Key max{-INFINITY,-INFINITY,-INFINITY};
	void Add(const Vertex& v) {
		const auto p = Position(v);
		for (size_t i = 0; i < 3; ++i) {
			min[i] = (std::min)(min[i],p[i]);
			max[i] = (std::max)(max[i],p[i]);
		}
	}
	Key Extent() const { return {max[0]-min[0],max[1]-min[1],max[2]-min[2]}; }
};
Bounds GetBounds(const Chunk& chunk) {
	Bounds bounds;
	for (const auto& surface : chunk) {
		for (const auto& triangle : surface.triangles) {
			for (const auto& v : triangle.vertices) bounds.Add(v);
		}
	}
	return bounds;
}
size_t Faces(const Chunk& chunk) {
	size_t total = 0;
	for (const auto& surface : chunk) total += surface.triangles.size();
	return total;
}
float Uniform(uint32_t& state) {
	state = state*1664525u+1013904223u;
	return float(state >> 8)/16777216.0f;
}

bool Cut(Chunk& chunk, uint32_t& state, Chunk& other) {
	const Bounds bounds = GetBounds(chunk);
	const Key size = bounds.Extent();
	const auto axis = static_cast<size_t>(std::max_element(size.begin(),size.end())-size.begin());
	if (size[axis] <= 0) return false;
	const auto epsilon = (std::max)(1e-10,double(size[axis])*1e-7);
	for (unsigned attempt = 0; attempt < 12; ++attempt) {
		Key normal{};
		Key point{};
		for (size_t i = 0; i < 3; ++i) {
			normal[i] = (Uniform(state)-0.5f)*0.85f;
			point[i] = bounds.min[i]+size[i]*(0.36f+Uniform(state)*0.28f);
		}
		normal[axis] = 1;
		const auto direction = Unit(Vec(normal));
		Chunk low, high;
		if (!Split(chunk,{direction,Dot(direction,Vec(point))},epsilon,low,high)) continue;
		const auto bigEnough = [&](const Chunk& output) {
			const auto extents = GetBounds(output).Extent();
			return *std::max_element(extents.begin(),extents.end()) >= size[axis]*0.03f;
		};
		if (!bigEnough(low) || !bigEnough(high)) continue;
		chunk = std::move(low);
		other = std::move(high);
		return true;
	}
	return false;
}

Piece Bake(const Chunk& chunk, const Model::ModelData& source) {
	const auto bounds = GetBounds(chunk);
	Piece piece;
	piece.pivot = {std::midpoint(bounds.min[0],bounds.max[0]), std::midpoint(bounds.min[1],bounds.max[1]),
		std::midpoint(bounds.min[2],bounds.max[2])};
	std::map<uint32_t, std::vector<const Triangle*>> groups;
	for (const auto& surface : chunk) {
		for (const auto& triangle : surface.triangles) groups[triangle.material].push_back(&triangle);
	}
	for (const auto& [material, triangles] : groups) {
		const auto first = static_cast<uint32_t>(piece.indices.size());
		for (const auto* triangle : triangles) {
			for (auto v : triangle->vertices) {
				v.position.x -= piece.pivot.x;
				v.position.y -= piece.pivot.y;
				v.position.z -= piece.pivot.z;
				piece.indices.push_back(static_cast<uint32_t>(piece.vertices.size()));
				piece.vertices.push_back(v);
			}
		}
		piece.subMeshes.push_back({material == kCutMaterial ? "Cut" : source.materials[material].name,
			first,static_cast<uint32_t>(piece.indices.size())-first,material});
	}
	return piece;
}

bool ValidatePieces(const Asset& asset, const Model::ModelData& source, std::string& diagnostic) {
	if (asset.pieces.size() != asset.recipe.pieceCount) return Fail(diagnostic,"Unexpected fracture piece count.");
	size_t total = 0;
	for (const auto& piece : asset.pieces) {
		if (!Scalar(piece.pivot.x) || !Scalar(piece.pivot.y) || !Scalar(piece.pivot.z) ||
			piece.indices.empty() || piece.indices.size() % 3 ||
			(total += piece.indices.size()/3) > kMaxOutputFaces ||
			piece.vertices.empty() || piece.vertices.size() > piece.indices.size() ||
			piece.subMeshes.empty() || piece.subMeshes.size() > source.materials.size()+1 ||
			!std::all_of(piece.vertices.begin(),piece.vertices.end(),VertexValid)) {
			return Fail(diagnostic,"Invalid piece bounds, vertex data, or mesh budget.");
		}
		std::vector<bool> usedMaterials(source.materials.size()+1);
		uint32_t end = 0;
		for (const auto& range : piece.subMeshes) {
			const auto material = range.materialIndex == kCutMaterial ? source.materials.size() : range.materialIndex;
			if (material >= usedMaterials.size() || usedMaterials[material] ||
				range.firstIndex != end || !range.indexCount || range.indexCount % 3 ||
				range.indexCount > piece.indices.size()-end) return Fail(diagnostic,"Invalid piece material or index range.");
			usedMaterials[material] = true;
			end += range.indexCount;
		}
		if (end != piece.indices.size()) return Fail(diagnostic,"Incomplete piece index ranges.");
		for (const auto& range : piece.subMeshes) {
			for (size_t i = range.firstIndex; i < range.firstIndex+range.indexCount; i += 3) {
				const auto a = piece.indices[i], b = piece.indices[i+1], c = piece.indices[i+2];
				if (a >= piece.vertices.size() || b >= piece.vertices.size() || c >= piece.vertices.size() ||
					!HasArea(piece.vertices[a],piece.vertices[b],piece.vertices[c])) {
					return Fail(diagnostic,"Piece has an invalid or degenerate triangle.");
				}
				if (range.materialIndex != kCutMaterial) continue;
				const auto& v = piece.vertices[a];
				const auto origin = Vec(Position(v));
				const auto face = Cross(Sub(Vec(Position(piece.vertices[b])),origin),
					Sub(Vec(Position(piece.vertices[c])),origin));
				if (Dot(face,v.normal) <= 0 || Dot(face,piece.vertices[b].normal) <= 0 ||
					Dot(face,piece.vertices[c].normal) <= 0) return Fail(diagnostic,"Invalid cut surface winding or normal.");
			}
		}
	}
	return true;
}

std::filesystem::path AssetPath(const std::string& value) {
	if (value.size() > 4096 || value.find('\0') != std::string::npos ||
		value.find(':') != std::string::npos) return {};
	auto path = StringUtility::ToPath(value).lexically_normal();
	if (path.empty() || path.has_root_path() || *path.begin() != L"resources" ||
		!path.filename().wstring().ends_with(L".fracture.json")) return {};
	return path;
}

bool ValidInitialSpeedScale(double value) {
	return std::isfinite(value) && value >= 0.25 && value <= 4.0;
}

Json Encode(const Asset& asset) {
	Json pieces = Json::array();
	for (const auto& piece : asset.pieces) {
		Json vertices = Json::array(), ranges = Json::array();
		for (const auto& v : piece.vertices) vertices.push_back({
			v.position.x,v.position.y,v.position.z,v.normal.x,v.normal.y,v.normal.z,v.texcoord.x,v.texcoord.y
		});
		for (const auto& mesh : piece.subMeshes) ranges.push_back({
			mesh.firstIndex,mesh.indexCount,mesh.materialIndex
		});
		pieces.push_back({
			{"pivot",{piece.pivot.x,piece.pivot.y,piece.pivot.z}},
			{"vertices",std::move(vertices)},{"indices",piece.indices},{"ranges",std::move(ranges)}
		});
	}
	const auto& recipe = asset.recipe;
	// 等倍は既存v1の構造で保存し、速度設定は生成レシピと分ける。
	const bool hasMotion = asset.initialSpeedScale != 1.0f;
	Json result = {
		{"version",hasMotion ? kMotionVersion : kGeometryOnlyVersion},{"generatorVersion",kGeneratorVersion},
		{"sourceModel",asset.sourceModel},{"sourceIdentity",asset.sourceIdentity},
		{"recipe",{{"pieceCount",recipe.pieceCount},{"seed",recipe.seed},{"subMeshes",recipe.subMeshes},
			{"cutColor",{recipe.cutColor.x,recipe.cutColor.y,recipe.cutColor.z,recipe.cutColor.w}}}},
		{"pieces",std::move(pieces)}
	};
	if (hasMotion) result["motion"] = {{"initialSpeedScale",asset.initialSpeedScale}};
	return result;
}

void Expect(bool condition) {
	if (!condition) throw std::invalid_argument("Invalid fracture asset data.");
}
bool ObjectOf(const Json& value, size_t fields) { return value.is_object() && value.size() == fields; }
bool ArrayOf(const Json& value, size_t count) { return value.is_array() && value.size() == count; }
uint32_t ReadIndex(const Json& value) {
	Expect(value.is_number_unsigned() && value.get<uint64_t>() <= UINT32_MAX);
	return value.get<uint32_t>();
}
float ReadFloat(const Json& value) {
	Expect(value.is_number());
	const double raw = value.get<double>();
	Expect(std::isfinite(raw) && std::abs(raw) <= kMaxCoordinate);
	return static_cast<float>(raw);
}
std::vector<uint32_t> ReadIndices(const Json& value, size_t max) {
	Expect(value.is_array() && value.size() <= max);
	std::vector<uint32_t> result;
	result.reserve(value.size());
	for (const auto& v : value) result.push_back(ReadIndex(v));
	return result;
}
Asset Decode(const Json& json, const Model::ModelData& source) {
	Asset asset;
	asset.sourceModel = json.at("sourceModel").get<std::string>();
	asset.sourceIdentity = json.at("sourceIdentity").get<std::string>();
	const auto& recipe = json.at("recipe");
	Expect(ObjectOf(recipe,4));
	asset.recipe.pieceCount = ReadIndex(recipe.at("pieceCount"));
	asset.recipe.seed = ReadIndex(recipe.at("seed"));
	asset.recipe.subMeshes = ReadIndices(recipe.at("subMeshes"),source.subMeshes.size());
	const auto& color = recipe.at("cutColor");
	Expect(ArrayOf(color,4));
	asset.recipe.cutColor = {ReadFloat(color[0]),ReadFloat(color[1]),ReadFloat(color[2]),ReadFloat(color[3])};

	const auto& pieces = json.at("pieces");
	Expect(asset.recipe.pieceCount > 0 && asset.recipe.pieceCount <= kMaxPieces &&
		ArrayOf(pieces,asset.recipe.pieceCount));
	size_t budget = 3*kMaxOutputFaces;
	for (const auto& p : pieces) {
		Expect(ObjectOf(p,4));
		auto& piece = asset.pieces.emplace_back();
		const auto& pivot = p.at("pivot");
		Expect(ArrayOf(pivot,3));
		piece.pivot = {ReadFloat(pivot[0]),ReadFloat(pivot[1]),ReadFloat(pivot[2])};
		piece.indices = ReadIndices(p.at("indices"),budget);
		budget -= piece.indices.size();
		const auto& vertices = p.at("vertices");
		Expect(vertices.is_array() && vertices.size() <= piece.indices.size());
		piece.vertices.reserve(vertices.size());
		for (const auto& v : vertices) {
			Expect(ArrayOf(v,8));
			piece.vertices.push_back({
				{ReadFloat(v[0]),ReadFloat(v[1]),ReadFloat(v[2]),1},
				{ReadFloat(v[6]),ReadFloat(v[7])},
				{ReadFloat(v[3]),ReadFloat(v[4]),ReadFloat(v[5])}
			});
		}
		const auto& ranges = p.at("ranges");
		Expect(ranges.is_array() && ranges.size() <= source.materials.size()+1);
		for (const auto& r : ranges) {
			Expect(ArrayOf(r,3));
			const auto material = ReadIndex(r[2]);
			Expect(material == kCutMaterial || material < source.materials.size());
			piece.subMeshes.push_back({material == kCutMaterial ? "Cut" : source.materials[material].name,
				ReadIndex(r[0]),ReadIndex(r[1]),material});
		}
	}
	return asset;
}

bool ReadBounded(const std::filesystem::path& path, std::string& text) {
	const auto size = std::filesystem::file_size(path);
	if (!size || size > kMaxFileBytes) return false;
	std::ifstream file(path,std::ios::binary);
	text.resize(static_cast<size_t>(size));
	return static_cast<bool>(file.read(text.data(),static_cast<std::streamsize>(size))) && file.peek() == EOF;
}

bool ReadEnvelope(const std::string& path, Json& json, float& initialSpeedScale, std::string& diagnostic) {
	const auto logical = AssetPath(path);
	if (logical.empty()) return Fail(diagnostic,"Choose a Project relative .fracture.json file.");
	const auto resources = std::filesystem::canonical(EditableResourcePath::ResolveResource(L"resources"));
	const auto file = std::filesystem::canonical(EditableResourcePath::ResolveResource(logical));
	std::string bytes;
	if (!Inside(file,resources) || !std::filesystem::is_regular_file(file) || !ReadBounded(file,bytes)) {
		return Fail(diagnostic,"Fracture file is outside the Project resources or exceeds the read limit.");
	}
	const auto depthLimit = [](int depth, Json::parse_event_t, Json&) {
		Expect(depth <= 8);
		return true;
	};
	json = Json::parse(bytes,depthLimit);
	const auto version = ReadIndex(json.at("version"));
	if ((version != kGeometryOnlyVersion && version != kMotionVersion) ||
		ReadIndex(json.at("generatorVersion")) != kGeneratorVersion) {
		return Fail(diagnostic,"Unsupported fracture format or generator version.");
	}
	for (const char* key : {"sourceModel","sourceIdentity","recipe","pieces"}) {
		if (!json.contains(key)) return Fail(diagnostic,"Missing fracture format fields.");
	}
	if (version == kGeometryOnlyVersion) {
		initialSpeedScale = 1.0f;
		return ObjectOf(json,6) || Fail(diagnostic,"Unexpected fields in fracture format v1.");
	}
	const auto motion = json.find("motion");
	if (!ObjectOf(json,7) || motion == json.end() || !ObjectOf(*motion,1) ||
		!motion->contains("initialSpeedScale") || !motion->at("initialSpeedScale").is_number()) {
		return Fail(diagnostic,"Fracture format v2 requires motion.initialSpeedScale.");
	}
	// floatへ丸める前に比較し、境界の外にあるJSON値も拒否する。
	const double scale = motion->at("initialSpeedScale").get<double>();
	if (!ValidInitialSpeedScale(scale)) return Fail(diagnostic,"Scatter speed must be between 0.25 and 4.0.");
	initialSpeedScale = static_cast<float>(scale);
	return true;
}

bool WriteDerived(const std::filesystem::path& target, const std::string& bytes, bool replace,
	std::string& diagnostic) {
	// 専用一時ファイルを同じディレクトリで確保し、完全な書込みの後だけ更新する。
	static std::atomic_uint32_t sequence{0};
	auto temporary = target;
	temporary += L"." + std::to_wstring(GetCurrentProcessId()) + L"." +
		std::to_wstring(sequence.fetch_add(1,std::memory_order_relaxed)) + L".tmp";
	const auto file = CreateFileW(temporary.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
	if (file == INVALID_HANDLE_VALUE) return Fail(diagnostic,"Could not prepare a temporary fracture file.");
	DWORD written = 0;
	const bool durable = WriteFile(file,bytes.data(),static_cast<DWORD>(bytes.size()),&written,nullptr) &&
		written == bytes.size() && FlushFileBuffers(file);
	const bool closed = CloseHandle(file) != 0;
	const DWORD flags = MOVEFILE_WRITE_THROUGH | (replace ? MOVEFILE_REPLACE_EXISTING : 0);
	if (durable && closed && MoveFileExW(temporary.c_str(),target.c_str(),flags)) return true;
	const DWORD moveError = durable && closed ? GetLastError() : ERROR_WRITE_FAULT;
	DeleteFileW(temporary.c_str());
	return Fail(diagnostic, !replace && (moveError == ERROR_ALREADY_EXISTS || moveError == ERROR_FILE_EXISTS)
		? "A fracture file already exists at this path. Choose a new name."
		: "Could not save the fracture asset.");
}
}

bool Generate(const std::string& sourceModel, const Model::ModelData& source,
	const Recipe& recipe, Asset& out, std::string& diagnostic) {
	diagnostic.clear();
	try {
		Asset result;
		result.sourceModel = NormalizeSource(sourceModel);
		if (result.sourceModel.empty() || !SourceExists(result.sourceModel)) return Fail(diagnostic,"Invalid source model path.");
		result.recipe = recipe;
		std::vector<Triangle> triangles;
		if (!ReadSource(source,recipe,result.sourceIdentity,&triangles,diagnostic)) return false;
		std::vector<Chunk> chunks(1);
		if (!MakeSurfaces(triangles,chunks.front(),diagnostic)) return false;
		std::vector<bool> unsplittable(1,false);
		uint32_t state = recipe.seed;
		while (chunks.size() < recipe.pieceCount) {
			size_t choice = chunks.size();
			double best = 0;
			for (size_t i = 0; i < chunks.size(); ++i) {
				if (unsplittable[i]) continue;
				const auto extent = Vec(GetBounds(chunks[i]).Extent());
				const double score = Dot(extent,extent);
				if (score > best) {
					best = score;
					choice = i;
				}
			}
			if (choice == chunks.size()) {
				return Fail(diagnostic,"Could not split the selected geometry. Use fewer pieces or repair the open/seamed cut contours.");
			}
			Chunk next;
			if (!Cut(chunks[choice],state,next)) {
				unsplittable[choice] = true;
				continue;
			}
			chunks.push_back(std::move(next));
			unsplittable.push_back(false);
			size_t faces = 0;
			for (const auto& chunk : chunks) faces += Faces(chunk);
			if (faces > kMaxOutputFaces) return Fail(diagnostic,"Generated triangle budget exceeded. Use fewer pieces.");
		}
		result.pieces.reserve(chunks.size());
		for (const auto& chunk : chunks) result.pieces.push_back(Bake(chunk,source));
		if (!ValidatePieces(result,source,diagnostic)) return false;
		out = std::move(result);
		return true;
	} catch (const std::exception&) {
		return Fail(diagnostic,"Fracture generation failed while reading the model path or processing the mesh.");
	}
}

bool Validate(const Asset& asset, const Model::ModelData& source, std::string& diagnostic) {
	diagnostic.clear();
	if (!ValidInitialSpeedScale(asset.initialSpeedScale)) return Fail(diagnostic,"Scatter speed must be between 0.25 and 4.0.");
	try {
		if (asset.sourceModel.empty() || NormalizeSource(asset.sourceModel) != asset.sourceModel ||
			!SourceExists(asset.sourceModel)) return Fail(diagnostic,"Invalid source model path.");
		std::string identity;
		if (!ReadSource(source,asset.recipe,identity,nullptr,diagnostic)) return false;
		if (identity != asset.sourceIdentity) return Fail(diagnostic,"Source geometry or material slots changed. Regenerate this fracture asset.");
		return ValidatePieces(asset,source,diagnostic);
	} catch (const std::exception&) {
		return Fail(diagnostic,"Fracture validation failed while resolving the source or checking geometry.");
	}
}

bool ReadSourceModel(const std::string& path, std::string& outSourceModel, std::string& diagnostic) {
	diagnostic.clear();
	try {
		Json json;
		float initialSpeedScale = 1.0f;
		if (!ReadEnvelope(path,json,initialSpeedScale,diagnostic)) return false;
		auto logical = json.at("sourceModel").get<std::string>();
		if (logical.empty() || NormalizeSource(logical) != logical || !SourceExists(logical)) {
			return Fail(diagnostic,"Invalid source model path.");
		}
		outSourceModel = std::move(logical);
		return true;
	} catch (const std::exception&) {
		return Fail(diagnostic,"Cannot read the fracture source model reference.");
	}
}

bool Load(const std::string& path, const std::string& sourceModel, const Model::ModelData& source,
	Asset& out, std::string& diagnostic) {
	diagnostic.clear();
	try {
		Json json;
		float initialSpeedScale = 1.0f;
		if (!ReadEnvelope(path,json,initialSpeedScale,diagnostic)) return false;
		Asset asset = Decode(json,source);
		asset.initialSpeedScale = initialSpeedScale;
		if (asset.sourceModel != NormalizeSource(sourceModel)) {
			return Fail(diagnostic,"Fracture asset belongs to a different source model.");
		}
		if (!Validate(asset,source,diagnostic)) return false;
		out = std::move(asset);
		return true;
	} catch (const std::exception&) {
		return Fail(diagnostic,"Cannot load fracture asset. Check the file, data types and format version.");
	}
}

static bool SaveImpl(const std::string& path, const Asset& asset, const Model::ModelData& source,
	bool replace, std::string& diagnostic) {
	if (!Validate(asset,source,diagnostic)) return false;
	try {
		const auto logical = AssetPath(path);
		if (logical.empty()) return Fail(diagnostic,"Choose a Project relative .fracture.json file.");
		const auto resources = std::filesystem::canonical(EditableResourcePath::ResolveForSave(L"resources"));
		const auto target = EditableResourcePath::ResolveForSave(logical);
		const auto parent = std::filesystem::weakly_canonical(target.parent_path());
		if (target.empty() || (parent != resources && !Inside(parent,resources)) ||
			std::filesystem::is_symlink(std::filesystem::symlink_status(target))) {
			return Fail(diagnostic,"The fracture destination is outside the Project resources.");
		}
		const auto bytes = Encode(asset).dump();
		if (bytes.size() > kMaxFileBytes) return Fail(diagnostic,"Serialized fracture file exceeds the write limit.");
		std::filesystem::create_directories(parent);
		return WriteDerived(parent/target.filename(),bytes,replace,diagnostic);
	} catch (const std::exception&) {
		return Fail(diagnostic,"Could not resolve or write the fracture asset.");
	}
}

bool Save(const std::string& path, const Asset& asset, const Model::ModelData& source, std::string& diagnostic) {
	return SaveImpl(path,asset,source,true,diagnostic);
}

bool SaveNew(const std::string& path, const Asset& asset, const Model::ModelData& source, std::string& diagnostic) {
	return SaveImpl(path,asset,source,false,diagnostic);
}
}


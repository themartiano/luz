#include "Hittables/Mesh.hpp"
#include "Utilities.hpp"
#include "Materials/Lambertian.hpp"
#include "Defaults.hpp"
#include "Sampler.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <memory>
#include <numeric>
#include <utility>

namespace
{
	constexpr std::size_t	MESH_BVH_LEAF_SIZE = 8;
	constexpr std::size_t	MESH_BVH_STACK_SIZE = 128;
	constexpr std::size_t	MESH_BVH_SAH_BINS = 12;
	constexpr double			MESH_BVH_CENTROID_EPSILON = 1e-12;

	struct	TraversalNode
	{
		std::size_t	index;
		double		near;
	};

	struct	BinnedSplit
	{
		bool		found = false;
		int			axis = 0;
		std::size_t	splitBin = 0;
		double		centroidMin = 0.0;
		double		binScale = 0.0;
	};

	struct	Bin
	{
		double		minX = std::numeric_limits<double>::infinity();
		double		minY = std::numeric_limits<double>::infinity();
		double		minZ = std::numeric_limits<double>::infinity();
		double		maxX = -std::numeric_limits<double>::infinity();
		double		maxY = -std::numeric_limits<double>::infinity();
		double		maxZ = -std::numeric_limits<double>::infinity();
		std::size_t	count = 0;
	};

	double	boxMinimumAxis(const AABB& box, int axis)
	{
		return (box.getMinimum()[axis]);
	}

	Vector3	boxCentroid(const AABB& box)
	{
		return ((box.getMinimum() + box.getMaximum()) / 2.0);
	}

	inline void	addBoxToBin(Bin& bin, const AABB& box)
	{
		const Vector3& bMin = box.getMinimum();
		const Vector3& bMax = box.getMaximum();

		bin.minX = std::min(bin.minX, bMin.getX());
		bin.minY = std::min(bin.minY, bMin.getY());
		bin.minZ = std::min(bin.minZ, bMin.getZ());
		bin.maxX = std::max(bin.maxX, bMax.getX());
		bin.maxY = std::max(bin.maxY, bMax.getY());
		bin.maxZ = std::max(bin.maxZ, bMax.getZ());
		bin.count++;
	}

	inline void	mergeBin(Bin& target, const Bin& source)
	{
		if (source.count == 0)
		{
			return;
		}
		target.minX = std::min(target.minX, source.minX);
		target.minY = std::min(target.minY, source.minY);
		target.minZ = std::min(target.minZ, source.minZ);
		target.maxX = std::max(target.maxX, source.maxX);
		target.maxY = std::max(target.maxY, source.maxY);
		target.maxZ = std::max(target.maxZ, source.maxZ);
		target.count += source.count;
	}

	inline double	binSurfaceArea(const Bin& bin)
	{
		const double x = std::max(0.0, bin.maxX - bin.minX);
		const double y = std::max(0.0, bin.maxY - bin.minY);
		const double z = std::max(0.0, bin.maxZ - bin.minZ);

		return (2.0 * ((x * y) + (x * z) + (y * z)));
	}

	struct	RaySlab
	{
		double	ox;
		double	oy;
		double	oz;
		double	ix;
		double	iy;
		double	iz;
		bool	negX;
		bool	negY;
		bool	negZ;
		bool	hasZeroAxis;
		bool	zeroDirection;
	};

	inline RaySlab	makeRaySlab(const Ray& ray)
	{
		const Vector3& origin = ray.getOrigin();
		const Vector3& direction = ray.getDirection();
		const Vector3& inverseDirection = ray.getInverseDirection();
		const double ix = inverseDirection.getX();
		const double iy = inverseDirection.getY();
		const double iz = inverseDirection.getZ();

		return (RaySlab{
			origin.getX(),
			origin.getY(),
			origin.getZ(),
			ix,
			iy,
			iz,
			ix < 0.0,
			iy < 0.0,
			iz < 0.0,
			(ix == 0.0 || iy == 0.0 || iz == 0.0),
			(direction.getX() == 0.0 && direction.getY() == 0.0 && direction.getZ() == 0.0)
		});
	}

	inline bool	boxHitDistanceNonZero(const AABB& box, const RaySlab& slab, double tMax, double& tNear)
	{
		const Vector3& minimum = box.getMinimum();
		const Vector3& maximum = box.getMaximum();
		const double x0 = slab.negX ? maximum.getX() : minimum.getX();
		const double x1 = slab.negX ? minimum.getX() : maximum.getX();
		const double y0 = slab.negY ? maximum.getY() : minimum.getY();
		const double y1 = slab.negY ? minimum.getY() : maximum.getY();
		const double z0 = slab.negZ ? maximum.getZ() : minimum.getZ();
		const double z1 = slab.negZ ? minimum.getZ() : maximum.getZ();

		const double tx0 = (x0 - slab.ox) * slab.ix;
		const double tx1 = (x1 - slab.ox) * slab.ix;
		const double ty0 = (y0 - slab.oy) * slab.iy;
		const double ty1 = (y1 - slab.oy) * slab.iy;
		const double tz0 = (z0 - slab.oz) * slab.iz;
		const double tz1 = (z1 - slab.oz) * slab.iz;

		double tMin = T_MIN;
		tMin = tx0 > tMin ? tx0 : tMin;
		tMax = tx1 < tMax ? tx1 : tMax;
		tMin = ty0 > tMin ? ty0 : tMin;
		tMax = ty1 < tMax ? ty1 : tMax;
		tMin = tz0 > tMin ? tz0 : tMin;
		tMax = tz1 < tMax ? tz1 : tMax;
		if (tMax <= tMin)
		{
			return (false);
		}
		tNear = tMin;
		return (true);
	}

	inline bool	boxHitDistanceWithZero(const AABB& box, const RaySlab& slab, double tMax, double& tNear)
	{
		double tMin = T_MIN;
		const Vector3& minimum = box.getMinimum();
		const Vector3& maximum = box.getMaximum();
		const double orig[3] = {slab.ox, slab.oy, slab.oz};
		const double inv[3] = {slab.ix, slab.iy, slab.iz};

		for (int axis = 0; axis < 3; axis++)
		{
			const double invD = inv[axis];
			if (invD == 0.0)
			{
				if (orig[axis] < minimum[axis] || orig[axis] > maximum[axis])
				{
					return (false);
				}
				continue;
			}
			double t0 = (minimum[axis] - orig[axis]) * invD;
			double t1 = (maximum[axis] - orig[axis]) * invD;
			if (invD < 0.0)
			{
				std::swap(t0, t1);
			}

			tMin = t0 > tMin ? t0 : tMin;
			tMax = t1 < tMax ? t1 : tMax;
			if (tMax <= tMin)
			{
				return (false);
			}
		}

		tNear = tMin;
		return (true);
	}

	inline bool	boxHitDistance(const AABB& box, const RaySlab& slab, double tMax, double& tNear)
	{
		if (!slab.hasZeroAxis)
		{
			return (boxHitDistanceNonZero(box, slab, tMax, tNear));
		}
		return (boxHitDistanceWithZero(box, slab, tMax, tNear));
	}

	AABB	boundingBoxForRange(
		const std::vector<AABB>& boxes,
		const std::vector<std::size_t>& indices,
		std::size_t start,
		std::size_t end
	)
	{
		if (start >= end)
		{
			return (AABB());
		}

		double minX = std::numeric_limits<double>::infinity();
		double minY = std::numeric_limits<double>::infinity();
		double minZ = std::numeric_limits<double>::infinity();
		double maxX = -std::numeric_limits<double>::infinity();
		double maxY = -std::numeric_limits<double>::infinity();
		double maxZ = -std::numeric_limits<double>::infinity();

		for (std::size_t i = start; i < end; i++)
		{
			const AABB& box = boxes[indices[i]];
			const Vector3& bMin = box.getMinimum();
			const Vector3& bMax = box.getMaximum();

			minX = std::min(minX, bMin.getX());
			minY = std::min(minY, bMin.getY());
			minZ = std::min(minZ, bMin.getZ());
			maxX = std::max(maxX, bMax.getX());
			maxY = std::max(maxY, bMax.getY());
			maxZ = std::max(maxZ, bMax.getZ());
		}

		return (AABB(Vector3(minX, minY, minZ), Vector3(maxX, maxY, maxZ)));
	}

	int	largestExtentAxis(const AABB& box)
	{
		const Vector3 extent = box.getMaximum() - box.getMinimum();

		if (extent.getX() >= extent.getY() && extent.getX() >= extent.getZ())
		{
			return (0);
		}
		if (extent.getY() >= extent.getZ())
		{
			return (1);
		}
		return (2);
	}

	std::size_t	binForCentroid(double centroid, double minimum, double scale)
	{
		std::size_t bin = static_cast<std::size_t>((centroid - minimum) * scale);

		if (bin >= MESH_BVH_SAH_BINS)
		{
			bin = MESH_BVH_SAH_BINS - 1;
		}
		return (bin);
	}

	std::size_t	packedBVHNodeReserve(std::size_t triangleCount)
	{
		if (triangleCount == 0)
		{
			return (0);
		}

		const std::size_t maxSize = std::numeric_limits<std::size_t>::max();
		const std::size_t leafCount = (triangleCount + MESH_BVH_LEAF_SIZE - 1) / MESH_BVH_LEAF_SIZE;
		std::size_t estimatedNodeCount = maxSize;
		if (leafCount <= maxSize / 2)
		{
			estimatedNodeCount = (leafCount * 2) - 1;
		}

		const std::size_t slack = std::max<std::size_t>(1024, estimatedNodeCount / 4);
		std::size_t reserve = maxSize;
		if (estimatedNodeCount <= maxSize - slack)
		{
			reserve = estimatedNodeCount + slack;
		}

		const std::size_t fullBinaryUpperBound = triangleCount <= maxSize / 2
			? triangleCount * 2
			: maxSize;
		return (std::min(reserve, fullBinaryUpperBound));
	}

	BinnedSplit	findBinnedSAHSplit(
		const std::vector<AABB>& boxes,
		const std::vector<Vector3>& centroids,
		const std::vector<std::size_t>& indices,
		std::size_t start,
		std::size_t end
	)
	{
		const std::size_t triangleCount = end - start;
		const std::size_t minimumSideCount = std::max<std::size_t>(1, triangleCount / 16);
		BinnedSplit bestSplit;
		double bestCost = std::numeric_limits<double>::infinity();

		double centroidMin[3] = {
			std::numeric_limits<double>::infinity(),
			std::numeric_limits<double>::infinity(),
			std::numeric_limits<double>::infinity()
		};
		double centroidMax[3] = {
			-std::numeric_limits<double>::infinity(),
			-std::numeric_limits<double>::infinity(),
			-std::numeric_limits<double>::infinity()
		};
		for (std::size_t i = start; i < end; i++)
		{
			const Vector3& c = centroids[indices[i]];
			centroidMin[0] = std::min(centroidMin[0], c.getX());
			centroidMax[0] = std::max(centroidMax[0], c.getX());
			centroidMin[1] = std::min(centroidMin[1], c.getY());
			centroidMax[1] = std::max(centroidMax[1], c.getY());
			centroidMin[2] = std::min(centroidMin[2], c.getZ());
			centroidMax[2] = std::max(centroidMax[2], c.getZ());
		}

		bool axisValid[3] = {false, false, false};
		double binScale[3] = {0.0, 0.0, 0.0};
		for (int axis = 0; axis < 3; axis++)
		{
			const double centroidExtent = centroidMax[axis] - centroidMin[axis];
			if (centroidExtent > MESH_BVH_CENTROID_EPSILON)
			{
				axisValid[axis] = true;
				binScale[axis] = static_cast<double>(MESH_BVH_SAH_BINS) / centroidExtent;
			}
		}
		if (!axisValid[0] && !axisValid[1] && !axisValid[2])
		{
			return (bestSplit);
		}

		std::array<std::array<Bin, MESH_BVH_SAH_BINS>, 3> axisBins;
		for (std::size_t i = start; i < end; i++)
		{
			const std::size_t triangleIndex = indices[i];
			const Vector3& c = centroids[triangleIndex];
			const AABB& box = boxes[triangleIndex];

			if (axisValid[0])
			{
				const std::size_t bin = binForCentroid(c.getX(), centroidMin[0], binScale[0]);
				addBoxToBin(axisBins[0][bin], box);
			}
			if (axisValid[1])
			{
				const std::size_t bin = binForCentroid(c.getY(), centroidMin[1], binScale[1]);
				addBoxToBin(axisBins[1][bin], box);
			}
			if (axisValid[2])
			{
				const std::size_t bin = binForCentroid(c.getZ(), centroidMin[2], binScale[2]);
				addBoxToBin(axisBins[2][bin], box);
			}
		}

		for (int axis = 0; axis < 3; axis++)
		{
			if (!axisValid[axis])
			{
				continue;
			}

			const auto& bins = axisBins[axis];
			std::array<Bin, MESH_BVH_SAH_BINS> leftBins;
			std::array<Bin, MESH_BVH_SAH_BINS> rightBins;
			Bin runningLeft;
			Bin runningRight;

			for (std::size_t i = 0; i < MESH_BVH_SAH_BINS; i++)
			{
				mergeBin(runningLeft, bins[i]);
				leftBins[i] = runningLeft;
			}
			for (std::size_t i = MESH_BVH_SAH_BINS; i > 0; i--)
			{
				const std::size_t binIndex = i - 1;

				mergeBin(runningRight, bins[binIndex]);
				rightBins[binIndex] = runningRight;
			}

			for (std::size_t splitBin = 0; splitBin + 1 < MESH_BVH_SAH_BINS; splitBin++)
			{
				const Bin& left = leftBins[splitBin];
				const Bin& right = rightBins[splitBin + 1];

				if (
					left.count < minimumSideCount
					|| right.count < minimumSideCount
				)
				{
					continue;
				}

				const double cost =
					(binSurfaceArea(left) * static_cast<double>(left.count))
					+ (binSurfaceArea(right) * static_cast<double>(right.count));
				if (cost < bestCost)
				{
					bestCost = cost;
					bestSplit.found = true;
					bestSplit.axis = axis;
					bestSplit.splitBin = splitBin;
					bestSplit.centroidMin = centroidMin[axis];
					bestSplit.binScale = binScale[axis];
				}
			}
		}

		return (bestSplit);
	}
}

/*
	Constructors
*/

// Constructs the Mesh with default values
Mesh::Mesh(void)
{
	this->_position = Vector3();
	this->_material = std::make_shared<Lambertian>(Color(0.6, 0.6, 0.6));
	this->_legacyBVH = BVHNode();
	this->_totalArea = 0.0;
	this->_usesPackedTriangles = false;
}

// Constructs the Mesh with custom values
Mesh::Mesh(Vector3 position, std::shared_ptr<Material> material, BVHNode bvh)
{
	this->_position = position;
	this->_material = material;
	this->_legacyBVH = bvh;
	this->_totalArea = 0.0;
	this->_usesPackedTriangles = false;
}

// Constructs the Mesh with custom values
Mesh::Mesh(Vector3 position, std::shared_ptr<Material> material, std::vector<std::shared_ptr<Hittable>> triangles)
{
	this->_position = position;
	this->_material = material;
	this->_totalArea = 0.0;
	this->_usesPackedTriangles = false;

	if (this->_trySetPackedTriangles(triangles))
	{
		return;
	}

	this->_legacyTriangles = std::move(triangles);
	this->_legacyBVH = BVHNode(this->_legacyTriangles);
	this->_computeLegacyTriangleAreas();
}

Mesh::Mesh(Vector3 position, std::shared_ptr<Material> material, std::vector<Triangle> triangles)
{
	this->_position = position;
	this->_material = material;
	this->_totalArea = 0.0;
	this->_usesPackedTriangles = false;
	this->_setPackedTriangles(std::move(triangles));
}

void	Mesh::_setPackedTriangles(std::vector<Triangle> triangles)
{
	this->_legacyTriangles.clear();
	this->_bvhTriangles.clear();
	this->_triangleBoundingBoxes.clear();
	this->_triangleCentroids.clear();
	this->_triangleIndices.clear();
	this->_packedBVHNodes.clear();
	this->_triangleAreaPrefixSums.clear();
	this->_triangles.clear();
	triangles.erase(
		std::remove_if(
			triangles.begin(),
			triangles.end(),
			[](const Triangle& triangle)
			{
				return (triangle.area() <= 0.0);
			}
		),
		triangles.end()
	);
	this->_triangles = std::move(triangles);

	this->_usesPackedTriangles = true;
	this->_computePackedTriangleAreas();
	this->_buildPackedBVH();
}

bool	Mesh::_trySetPackedTriangles(const std::vector<std::shared_ptr<Hittable>>& triangles)
{
	std::vector<Triangle> packedTriangles;

	packedTriangles.reserve(triangles.size());
	for (const std::shared_ptr<Hittable>& hittable : triangles)
	{
		const std::shared_ptr<Triangle> triangle = std::dynamic_pointer_cast<Triangle>(hittable);

		if (!triangle)
		{
			return (false);
		}
		packedTriangles.push_back(*triangle);
	}

	this->_setPackedTriangles(std::move(packedTriangles));
	return (true);
}

void	Mesh::_buildPackedBVH(void)
{
	this->_triangleBoundingBoxes.clear();
	this->_triangleCentroids.clear();
	this->_triangleIndices.clear();
	this->_packedBVHNodes.clear();

	if (this->_triangles.empty())
	{
		return;
	}

	this->_triangleBoundingBoxes.reserve(this->_triangles.size());
	this->_triangleCentroids.reserve(this->_triangles.size());
	this->_triangleIndices.resize(this->_triangles.size());
	std::iota(this->_triangleIndices.begin(), this->_triangleIndices.end(), 0);

	for (const Triangle& triangle : this->_triangles)
	{
		AABB boundingBox;

		triangle.createBoundingBox(boundingBox);
		this->_triangleBoundingBoxes.push_back(boundingBox);
		this->_triangleCentroids.push_back(boxCentroid(boundingBox));
	}

	this->_packedBVHNodes.reserve(packedBVHNodeReserve(this->_triangles.size()));
	this->_buildPackedBVHNode(0, this->_triangleIndices.size());
	this->_bvhTriangles.clear();
	this->_bvhTriangles.reserve(this->_triangleIndices.size());
	for (std::size_t triangleIndex : this->_triangleIndices)
	{
		this->_bvhTriangles.push_back(this->_triangles[triangleIndex]);
	}
	std::vector<AABB>().swap(this->_triangleBoundingBoxes);
	std::vector<Vector3>().swap(this->_triangleCentroids);
	std::vector<std::size_t>().swap(this->_triangleIndices);
	this->_packedBVHNodes.shrink_to_fit();
}

std::size_t	Mesh::_buildPackedBVHNode(std::size_t start, std::size_t end)
{
	const std::size_t nodeIndex = this->_packedBVHNodes.size();
	const std::size_t triangleCount = end - start;
	const AABB nodeBox = boundingBoxForRange(
		this->_triangleBoundingBoxes,
		this->_triangleIndices,
		start,
		end
	);

	this->_packedBVHNodes.push_back(PackedBVHNode());
	this->_packedBVHNodes[nodeIndex].boundingBox = nodeBox;
	if (nodeIndex == 0)
	{
		this->_boundingBox = nodeBox;
	}

	if (triangleCount <= MESH_BVH_LEAF_SIZE)
	{
		this->_packedBVHNodes[nodeIndex].rightOrStart = start;
		this->_packedBVHNodes[nodeIndex].leafCount = triangleCount;
		return (nodeIndex);
	}

	const BinnedSplit split = findBinnedSAHSplit(
		this->_triangleBoundingBoxes,
		this->_triangleCentroids,
		this->_triangleIndices,
		start,
		end
	);
	std::size_t mid = start;
	if (split.found)
	{
		auto splitIt = std::partition(
			this->_triangleIndices.begin() + start,
			this->_triangleIndices.begin() + end,
			[this, split](std::size_t triangleIndex)
			{
				const std::size_t bin = binForCentroid(
					this->_triangleCentroids[triangleIndex][split.axis],
					split.centroidMin,
					split.binScale
				);

				return (bin <= split.splitBin);
			}
		);
		mid = static_cast<std::size_t>(splitIt - this->_triangleIndices.begin());
	}

	if (mid == start || mid == end)
	{
		const int axis = largestExtentAxis(nodeBox);

		mid = start + triangleCount / 2;
		std::nth_element(
			this->_triangleIndices.begin() + start,
			this->_triangleIndices.begin() + mid,
			this->_triangleIndices.begin() + end,
			[this, axis](std::size_t first, std::size_t second)
			{
				const double firstCentroid = this->_triangleCentroids[first][axis];
				const double secondCentroid = this->_triangleCentroids[second][axis];

				if (firstCentroid == secondCentroid)
				{
					return (boxMinimumAxis(this->_triangleBoundingBoxes[first], axis)
						< boxMinimumAxis(this->_triangleBoundingBoxes[second], axis));
				}
				return (firstCentroid < secondCentroid);
			}
		);
	}

	this->_buildPackedBVHNode(start, mid);
	const std::size_t rightChild = this->_buildPackedBVHNode(mid, end);
	this->_packedBVHNodes[nodeIndex].rightOrStart = rightChild;
	this->_packedBVHNodes[nodeIndex].leafCount = 0;

	return (nodeIndex);
}

void	Mesh::_computePackedTriangleAreas(void)
{
	this->_triangleAreaPrefixSums.clear();
	this->_triangleAreaPrefixSums.reserve(this->_triangles.size());
	this->_totalArea = 0.0;

	for (const Triangle& triangle : this->_triangles)
	{
		this->_totalArea += triangle.area();
		this->_triangleAreaPrefixSums.push_back(this->_totalArea);
	}
}

void	Mesh::_computeLegacyTriangleAreas(void)
{
	this->_triangleAreaPrefixSums.clear();
	this->_triangleAreaPrefixSums.reserve(this->_legacyTriangles.size());
	this->_totalArea = 0.0;

	for (const std::shared_ptr<Hittable>& hittable : this->_legacyTriangles)
	{
		const std::shared_ptr<Triangle> triangle = std::dynamic_pointer_cast<Triangle>(hittable);

		if (triangle)
		{
			this->_totalArea += triangle->area();
		}
		this->_triangleAreaPrefixSums.push_back(this->_totalArea);
	}
}

const Triangle*	Mesh::_surfaceTriangle(std::size_t index) const
{
	if (this->_usesPackedTriangles)
	{
		if (index >= this->_triangles.size())
		{
			return (nullptr);
		}
		return (&this->_triangles[index]);
	}
	if (index >= this->_legacyTriangles.size())
	{
		return (nullptr);
	}
	return (dynamic_cast<const Triangle*>(this->_legacyTriangles[index].get()));
}

// Returns the Mesh's material
Material*	Mesh::getMaterial(void) const
{
	return (this->_material.get());
}

// Calculates if the Mesh's BVH is hit by 'ray', is closer than 't_max' and farther than T_MIN
bool	Mesh::hit(Ray& ray, HitRecord& hitRecord, double t_min, double t_max) const
{
	if (!this->_usesPackedTriangles)
	{
		return (this->_legacyBVH.hit(ray, hitRecord, t_min, t_max));
	}
	if (this->_packedBVHNodes.empty())
	{
		return (false);
	}

	const RaySlab slab = makeRaySlab(ray);
	if (slab.zeroDirection)
	{
		return (false);
	}

	const PackedBVHNode* const nodes = this->_packedBVHNodes.data();
	const Triangle* const triangles = this->_bvhTriangles.data();
	double rootNear = 0.0;

	if (!boxHitDistance(nodes[0].boundingBox, slab, t_max, rootNear))
	{
		return (false);
	}

	std::array<TraversalNode, MESH_BVH_STACK_SIZE> stack;
	std::size_t stackSize = 0;
	bool hitAnything = false;
	double closestHit = t_max;
	HitRecord triangleHitRecord;

	stack[stackSize++] = {0, rootNear};
	while (stackSize > 0)
	{
		const TraversalNode stackNode = stack[--stackSize];
		if (stackNode.near >= closestHit)
		{
			continue;
		}
		const std::size_t nodeIndex = stackNode.index;
		const PackedBVHNode& node = nodes[nodeIndex];

		if (node.leafCount != 0)
		{
			const Triangle* const leafStart = triangles + node.rightOrStart;
			const std::size_t leafCount = node.leafCount;
			for (std::size_t i = 0; i < leafCount; i++)
			{
				if (leafStart[i].hit(ray, triangleHitRecord, t_min, closestHit))
				{
					hitRecord = triangleHitRecord;
					closestHit = triangleHitRecord.t0;
					hitAnything = true;
				}
			}
			continue;
		}

		const std::size_t leftIndex = nodeIndex + 1;
		const std::size_t rightIndex = node.rightOrStart;
		const PackedBVHNode& leftNode = nodes[leftIndex];
		const PackedBVHNode& rightNode = nodes[rightIndex];
		double leftNear = 0.0;
		double rightNear = 0.0;
		const bool hitLeft = boxHitDistance(leftNode.boundingBox, slab, closestHit, leftNear);
		const bool hitRight = boxHitDistance(rightNode.boundingBox, slab, closestHit, rightNear);

		if (hitLeft && hitRight)
		{
			if (leftNear < rightNear)
			{
				stack[stackSize++] = {rightIndex, rightNear};
				stack[stackSize++] = {leftIndex, leftNear};
			}
			else
			{
				stack[stackSize++] = {leftIndex, leftNear};
				stack[stackSize++] = {rightIndex, rightNear};
			}
		}
		else if (hitLeft)
		{
			stack[stackSize++] = {leftIndex, leftNear};
		}
		else if (hitRight)
		{
			stack[stackSize++] = {rightIndex, rightNear};
		}
	}

	return (hitAnything);
}

bool	Mesh::hitAny(Ray& ray, double t_min, double t_max) const
{
	if (!this->_usesPackedTriangles)
	{
		return (this->_legacyBVH.hitAny(ray, t_min, t_max));
	}
	if (this->_packedBVHNodes.empty())
	{
		return (false);
	}

	const RaySlab slab = makeRaySlab(ray);
	if (slab.zeroDirection)
	{
		return (false);
	}

	const PackedBVHNode* const nodes = this->_packedBVHNodes.data();
	const Triangle* const triangles = this->_bvhTriangles.data();
	double rootNear = 0.0;

	if (!boxHitDistance(nodes[0].boundingBox, slab, t_max, rootNear))
	{
		return (false);
	}

	std::array<TraversalNode, MESH_BVH_STACK_SIZE> stack;
	std::size_t stackSize = 0;

	stack[stackSize++] = {0, rootNear};
	while (stackSize > 0)
	{
		const TraversalNode stackNode = stack[--stackSize];
		const std::size_t nodeIndex = stackNode.index;
		const PackedBVHNode& node = nodes[nodeIndex];

		if (node.leafCount != 0)
		{
			const Triangle* const leafStart = triangles + node.rightOrStart;
			const std::size_t leafCount = node.leafCount;
			for (std::size_t i = 0; i < leafCount; i++)
			{
				if (leafStart[i].hitAny(ray, t_min, t_max))
				{
					return (true);
				}
			}
			continue;
		}

		const std::size_t leftIndex = nodeIndex + 1;
		const std::size_t rightIndex = node.rightOrStart;
		const PackedBVHNode& leftNode = nodes[leftIndex];
		const PackedBVHNode& rightNode = nodes[rightIndex];
		double leftNear = 0.0;
		double rightNear = 0.0;
		const bool hitLeft = boxHitDistance(leftNode.boundingBox, slab, t_max, leftNear);
		const bool hitRight = boxHitDistance(rightNode.boundingBox, slab, t_max, rightNear);

		if (hitLeft && hitRight)
		{
			if (leftNear < rightNear)
			{
				stack[stackSize++] = {rightIndex, rightNear};
				stack[stackSize++] = {leftIndex, leftNear};
			}
			else
			{
				stack[stackSize++] = {leftIndex, leftNear};
				stack[stackSize++] = {rightIndex, rightNear};
			}
		}
		else if (hitLeft)
		{
			stack[stackSize++] = {leftIndex, leftNear};
		}
		else if (hitRight)
		{
			stack[stackSize++] = {rightIndex, rightNear};
		}
	}

	return (false);
}

// Returns the AABB / bounding box for this Mesh's BVH
bool	Mesh::createBoundingBox(AABB& outputBoundingBox) const
{
	if (!this->_usesPackedTriangles)
	{
		return (this->_legacyBVH.createBoundingBox(outputBoundingBox));
	}
	if (this->_packedBVHNodes.empty())
	{
		return (false);
	}

	outputBoundingBox = this->_boundingBox;
	return (true);
}

double	Mesh::surfaceArea(void) const
{
	return (this->_totalArea);
}

std::size_t	Mesh::surfaceElementCount(void) const
{
	if (this->_usesPackedTriangles)
	{
		return (this->_triangles.size());
	}
	return (this->_legacyTriangles.size());
}

double	Mesh::transformedSurfaceElementArea(
	std::size_t index,
	const std::function<Vector3(const Vector3&)>& transformPoint
) const
{
	const Triangle* const triangle = this->_surfaceTriangle(index);
	if (!triangle)
	{
		return (0.0);
	}

	const Vector3 vertex0 = transformPoint(triangle->getVertex0());
	const Vector3 vertex1 = transformPoint(triangle->getVertex1());
	const Vector3 vertex2 = transformPoint(triangle->getVertex2());
	const double area = Utilities::vectorLength(Utilities::cross(vertex1 - vertex0, vertex2 - vertex0)) / 2.0;
	if (!std::isfinite(area) || area <= 0.0)
	{
		return (0.0);
	}
	return (area);
}

double	Mesh::transformedSurfaceArea(const std::function<Vector3(const Vector3&)>& transformPoint) const
{
	double area = 0.0;
	const std::size_t elementCount = this->surfaceElementCount();

	for (std::size_t index = 0; index < elementCount; index++)
	{
		area += this->transformedSurfaceElementArea(index, transformPoint);
	}
	if (!std::isfinite(area) || area <= 0.0)
	{
		return (0.0);
	}
	return (area);
}

bool	Mesh::sampleSurface(Vector3& position, Vector3& normal) const
{
	if (this->_triangleAreaPrefixSums.empty() || this->_totalArea <= 0.0)
	{
		return (false);
	}

	const double targetArea = Sampler::sample1D(Sampler::DIM_LIGHT_SURFACE_SELECTION) * this->_totalArea;
	const auto areaIt = std::lower_bound(
		this->_triangleAreaPrefixSums.begin(),
		this->_triangleAreaPrefixSums.end(),
		targetArea
	);
	const std::size_t randomIndex = std::min<std::size_t>(
		static_cast<std::size_t>(areaIt - this->_triangleAreaPrefixSums.begin()),
		this->_triangleAreaPrefixSums.size() - 1
	);
	const double previousArea = randomIndex == 0
		? 0.0
		: this->_triangleAreaPrefixSums[randomIndex - 1];
	const double selectedArea = this->_triangleAreaPrefixSums[randomIndex] - previousArea;
	if (selectedArea <= 0.0)
	{
		return (false);
	}

	return (this->sampleSurfaceElement(randomIndex, position, normal));
}

bool	Mesh::sampleSurfaceElement(std::size_t index, Vector3& position, Vector3& normal) const
{
	const Triangle* const triangle = this->_surfaceTriangle(index);
	if (!triangle)
	{
		return (false);
	}
	return (triangle->sampleSurface(position, normal));
}

double	Mesh::pdfValue(const Vector3& origin, const Vector3& vec) const
{
	if (this->_triangleAreaPrefixSums.empty() || this->_totalArea <= 0.0)
	{
		return (0.0);
	}

	Ray ray(origin, vec);
	HitRecord hitRecord;

	if (!this->hit(ray, hitRecord, T_MIN, T_MAX))
	{
		return (0.0);
	}

	const double distanceSquared = hitRecord.t0 * hitRecord.t0 * Utilities::vectorLengthSquared(vec);
	const double cosine = std::fabs(Utilities::dot(vec, hitRecord.normal) / Utilities::vectorLength(vec));
	if (cosine <= 0.0)
	{
		return (0.0);
	}

	return (distanceSquared / (cosine * this->_totalArea));
}

Vector3	Mesh::random(const Vector3& origin) const
{
	if (this->_triangleAreaPrefixSums.empty() || this->_totalArea <= 0.0)
	{
		return (Hittable::random(origin));
	}

	const double targetArea = Sampler::sample1D(Sampler::DIM_LIGHT_SURFACE_SELECTION) * this->_totalArea;
	const auto areaIt = std::lower_bound(
		this->_triangleAreaPrefixSums.begin(),
		this->_triangleAreaPrefixSums.end(),
		targetArea
	);
	const std::size_t randomIndex = std::min<std::size_t>(
		static_cast<std::size_t>(areaIt - this->_triangleAreaPrefixSums.begin()),
		this->_triangleAreaPrefixSums.size() - 1
	);

	if (this->_usesPackedTriangles)
	{
		return (this->_triangles[randomIndex].random(origin));
	}

	return (this->_legacyTriangles[randomIndex]->random(origin));
}

bool	Mesh::sampleLight(const Vector3& origin, HittableLightSample& sample) const
{
	sample = HittableLightSample();
	if (this->_triangleAreaPrefixSums.empty() || this->_totalArea <= 0.0)
	{
		return (false);
	}

	const double targetArea = Sampler::sample1D(Sampler::DIM_LIGHT_SURFACE_SELECTION) * this->_totalArea;
	const auto areaIt = std::lower_bound(
		this->_triangleAreaPrefixSums.begin(),
		this->_triangleAreaPrefixSums.end(),
		targetArea
	);
	const std::size_t randomIndex = std::min<std::size_t>(
		static_cast<std::size_t>(areaIt - this->_triangleAreaPrefixSums.begin()),
		this->_triangleAreaPrefixSums.size() - 1
	);
	const double previousArea = randomIndex == 0
		? 0.0
		: this->_triangleAreaPrefixSums[randomIndex - 1];
	const double selectedArea = this->_triangleAreaPrefixSums[randomIndex] - previousArea;
	if (selectedArea <= 0.0)
	{
		return (false);
	}

	bool sampled = false;
	if (this->_usesPackedTriangles)
	{
		sampled = this->_triangles[randomIndex].sampleLight(origin, sample);
	}
	else
	{
		sampled = this->_legacyTriangles[randomIndex]->sampleLight(origin, sample);
	}
	if (!sampled || !sample.valid)
	{
		sample = HittableLightSample();
		return (false);
	}

	sample.pdf *= selectedArea / this->_totalArea;
	sample.valid = std::isfinite(sample.pdf) && sample.pdf > 0.0;
	return (sample.valid);
}

bool	Mesh::sampleEmission(HittableEmissionSample& sample) const
{
	sample = HittableEmissionSample();
	if (this->_triangleAreaPrefixSums.empty() || this->_totalArea <= 0.0)
	{
		return (false);
	}

	const double targetArea = Sampler::sample1D(Sampler::DIM_LIGHT_SURFACE_SELECTION) * this->_totalArea;
	const auto areaIt = std::lower_bound(
		this->_triangleAreaPrefixSums.begin(),
		this->_triangleAreaPrefixSums.end(),
		targetArea
	);
	const std::size_t randomIndex = std::min<std::size_t>(
		static_cast<std::size_t>(areaIt - this->_triangleAreaPrefixSums.begin()),
		this->_triangleAreaPrefixSums.size() - 1
	);
	const double previousArea = randomIndex == 0
		? 0.0
		: this->_triangleAreaPrefixSums[randomIndex - 1];
	const double selectedArea = this->_triangleAreaPrefixSums[randomIndex] - previousArea;
	if (selectedArea <= 0.0)
	{
		return (false);
	}

	bool sampled = false;
	if (this->_usesPackedTriangles)
	{
		sampled = this->_triangles[randomIndex].sampleEmission(sample);
	}
	else
	{
		sampled = this->_legacyTriangles[randomIndex]->sampleEmission(sample);
	}
	if (!sampled || !sample.valid)
	{
		sample = HittableEmissionSample();
		return (false);
	}

	sample.powerScale *= this->_totalArea / selectedArea;
	sample.valid = std::isfinite(sample.powerScale) && sample.powerScale > 0.0;
	return (sample.valid);
}

double	Mesh::lightSelectionWeight(void) const
{
	if (!this->_material)
	{
		return (0.0);
	}

	const double luminance = Utilities::luminance(this->_material->emitted());
	if (this->_totalArea <= 0.0 || !std::isfinite(luminance) || luminance <= 0.0)
	{
		return (0.0);
	}
	return (this->_totalArea * luminance);
}

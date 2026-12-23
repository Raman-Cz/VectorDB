"""The compared products by name."""
from bench.compare.products.base import Product
from bench.compare.products.chroma import ChromaProduct
from bench.compare.products.lance import LanceProduct
from bench.compare.products.qdrant import QdrantProduct
from bench.compare.products.vecwell import VecwellLibraryProduct, VecwellServerProduct

PRODUCTS: dict[str, type[Product]] = {
    product.name: product
    for product in (VecwellServerProduct, VecwellLibraryProduct, QdrantProduct, ChromaProduct, LanceProduct)
}

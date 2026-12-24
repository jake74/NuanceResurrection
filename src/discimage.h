// A disc image as a run of 2048-byte sectors, whatever file it is kept in:
// a plain image (.iso, .img) or a CHD, which is decompressed as it is read.
#ifndef DISCIMAGE_H
#define DISCIMAGE_H

#include <cstddef>
#include <cstdint>
#include <memory>

class DiscImage
{
public:
  virtual ~DiscImage() = default;

  // Copies up to 'size' bytes from 'offset' in the plain image to 'dst' and
  // returns how many; fewer means the end of the image or a read error.
  // May be called from several threads at once.
  virtual size_t read(uint64_t offset, void* dst, size_t size) = 0;

  // A read has failed for a reason other than the end of the image.
  virtual bool failed() const = 0;
};

// Opens an image, recognising a CHD by its content rather than its name.
// Returns null if it cannot be opened. A CHD is kept open for the next call
// with the same path, as opening one means decoding its hunk map; a plain image is not.
std::shared_ptr<DiscImage> OpenDiscImage(const char* path);

// Lets go of the CHD kept open by OpenDiscImage(), if any.
void CloseDiscImage();

#endif

//
// cloud: archive extraction shared by the settings page and the SD card file
// manager.
//

#pragma once

#include <functional>
#include <string>

namespace cloud {

/// True when the file name carries an archive extension this build can open.
bool isArchiveFile(const std::string& path);

/// Extracts `archivePath` into a fresh sibling folder named after it, behind
/// the progress card. Does nothing while another extraction is running.
/// `onFinished` runs once the progress card is gone, before the result card.
void unpackArchiveBeside(const std::string& archivePath,
                         std::function<void()> onFinished = nullptr);

}  // namespace cloud

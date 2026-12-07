#ifndef REFERENCE_REMUX_H
#define REFERENCE_REMUX_H

#include <filesystem>
#include <string>

class ReferenceRemux {
public:
	explicit ReferenceRemux(const std::string& extension, bool quicktime);
	~ReferenceRemux();

	ReferenceRemux(const ReferenceRemux&) = delete;
	ReferenceRemux& operator=(const ReferenceRemux&) = delete;

	std::string write(const std::string& source) const;

private:
	std::filesystem::path directory_;
	std::filesystem::path file_;
	bool quicktime_;
};

#endif // REFERENCE_REMUX_H

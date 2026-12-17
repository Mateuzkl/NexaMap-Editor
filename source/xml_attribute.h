#ifndef RME_XML_ATTRIBUTE_H_
#define RME_XML_ATTRIBUTE_H_

#include <cstdint>
#include <limits>

#include <pugixml.hpp>

[[nodiscard]] inline uint32_t xmlAttributeAsUint32(const pugi::xml_attribute& attribute, uint32_t fallback = 0) {
	const long long value = attribute.as_llong(-1);
	if (value < 0 || value > std::numeric_limits<uint32_t>::max()) {
		return fallback;
	}
	return static_cast<uint32_t>(value);
}

// Use for fields whose format is explicitly limited to 16 bits.
[[nodiscard]] inline uint16_t xmlAttributeAsUint16(const pugi::xml_attribute& attribute, uint16_t fallback = 0) {
	// as_llong saturates on overflow, so every out-of-range text stays out of range.
	const long long value = attribute.as_llong(-1);
	if (value < 0 || value > std::numeric_limits<uint16_t>::max()) {
		return fallback;
	}
	return static_cast<uint16_t>(value);
}

#endif

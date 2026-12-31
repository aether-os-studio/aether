find ambus -type f -name "*.[hc]" -exec clang-format -i '{}' \;
find drivers -type f -name "*.[hc]" -exec clang-format -i '{}' \;
find kernel -type f -name "*.[hc]" -exec clang-format -i '{}' \;
find sys -type f -name "*.[hc]" -exec clang-format -i '{}' \;
find tests -type f -name "*.[hc]" -exec clang-format -i '{}' \;
find user/ports -type f -name "*.[hc]" -exec clang-format -i '{}' \;

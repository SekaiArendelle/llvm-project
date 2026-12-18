// RUN: %clang_analyze_cc1 -std=c++2b -verify %s \
// RUN:   -analyzer-checker=core,cplusplus \
// RUN:   -analyzer-checker=alpha.cplusplus.MismatchedIterator \
// RUN:   -analyzer-checker=alpha.cplusplus.InvalidatedIterator \
// RUN:   -analyzer-config aggressive-binary-operation-simplification=true \
// RUN:   -analyzer-config c++-container-inlining=false

struct Container {
  int *begin(this Container &self);
  int *end(this Container &self);
  void clear(this Container &self);
  void erase(this Container &self, int *position);
};

void mismatched_comparison(Container &lhs, Container &rhs) {
  if (lhs.begin() != rhs.end()) { // expected-warning {{Iterators of different containers}}
  }
}

void mismatched_erase(Container &lhs, Container &rhs) {
  rhs.erase(lhs.begin()); // expected-warning {{Container accessed using foreign iterator argument}}
}

void invalidated_by_modifier(Container &container) {
  int *iterator = container.begin();
  container.clear();
  (void)*iterator; // expected-warning {{Invalidated iterator accessed}}
}

struct RvalueContainer {
  int *begin(this RvalueContainer &&self);
  int *end(this RvalueContainer &&self);
  void clear(this RvalueContainer &&self);
};

void mismatched_comparison_through_rvalue_reference(RvalueContainer &lhs,
                                                    RvalueContainer &rhs) {
  // expected-warning@+1 {{Iterators of different containers}}
  if (static_cast<RvalueContainer &&>(lhs).begin() !=
      static_cast<RvalueContainer &&>(rhs).end()) {
  }
}

void invalidated_through_rvalue_reference(RvalueContainer &container) {
  int *iterator = static_cast<RvalueContainer &&>(container).begin();
  static_cast<RvalueContainer &&>(container).clear();
  (void)*iterator; // expected-warning {{Invalidated iterator accessed}}
}

struct ExplicitIterator {
  ExplicitIterator(const ExplicitIterator &);
  ExplicitIterator &operator=(const ExplicitIterator &);
  ~ExplicitIterator();

  ExplicitIterator &operator++(this ExplicitIterator &self);
  ExplicitIterator operator++(this ExplicitIterator &self, int);
  int &operator*(this ExplicitIterator &self);
  bool operator!=(this const ExplicitIterator &self,
                  const ExplicitIterator &other);
};

struct IteratorContainer {
  ExplicitIterator begin();
  ExplicitIterator end();
};

void explicitly_object_parameterized_iterator(IteratorContainer &lhs,
                                              IteratorContainer &rhs) {
  if (lhs.begin() != rhs.end()) { // expected-warning {{Iterators of different containers}}
  }
}
